//
// XpuKernelExtentProofTests — an index shown under a buffer's stated extent needs no check (kernel-buffer-extents
// spec §4, §5). Each form has the case that is shown, with the block holding no check on the buffer and the
// results right, and the cases that must not be: off by one, a sign not tested, a size the kernel computed.
//

#include "gtest/gtest.h"
#include "../PortableEnv.h"
#include "XpuDeviceTestUtil.h"

#include "../jit/JitTestHelper.h"

#include "cajeta/xpu/core/XpuAttributes.h"
#include "cajeta/xpu/cpu/CpuRegistration.h"
#include "cajeta/xpu/amd/AmdgpuRegistration.h"
#include "cajeta/xpu/core/KernelManifest.h"

#include "cajeta/compile/Compiler.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/method/Method.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <unistd.h>
#include <string>
#include <vector>
#include "KernelLoweringProbe.h"

using cajeta::Compiler;
using cajeta::MethodPtr;
using cajeta_test::CajetaJit;

namespace {

using cajeta::xpu::probe::compileForInspection;

// Kernels that read `x`, their second argument, at a row-major index, and their launches. `x` is always
// larger than what is stated of it, so that an index past the extent is still inside the buffer.
const char* kRows = R"CJ(package test;
import cajeta.lang.String;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.XpuLaunchException;
public class M {
    @Kernel public static void tested(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                      uint32 n, uint32 h, uint32 w, uint32 i, uint32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) { if (i < h && j < w) { out[p] = x[(p * h + i) * w + j]; } }
    }
    @Kernel public static void looped(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                      uint32 n, uint32 h, uint32 w) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            int32 acc = 0;
            uint32 i = 0;
            while (i < h) {
                uint32 j = 0;
                while (j < w) { acc = acc + x[(p * h + i) * w + j]; j = j + 1; }
                i = i + 1;
            }
            out[p] = acc;
        }
    }
    @Kernel public static void loose(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                     uint32 n, uint32 h, uint32 w, uint32 i, uint32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) { if (i <= h && j < w) { out[p] = x[(p * h + i) * w + j]; } }
    }
    @Kernel public static void signedBoth(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                          uint32 n, uint32 h, uint32 w, int32 i, int32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            if (i >= 0 && i < (int32) h && j >= 0 && j < (int32) w) {
                uint32 xi = (p * h + (uint32) i) * w + (uint32) j;
                out[p] = x[xi];
            }
        }
    }
    @Kernel public static void signedIndex(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                           uint32 n, uint32 h, uint32 w, int32 i, int32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            if (i >= 0 && i < (int32) h && j >= 0 && j < (int32) w) {
                int32 xi = (int32) ((p * h + (uint32) i) * w + (uint32) j);
                out[p] = x[xi];
            }
        }
    }
    @Kernel public static void signedAbove(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                           uint32 n, uint32 h, uint32 w, int32 i, int32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            if (i < (int32) h && j >= 0 && j < (int32) w) {
                uint32 xi = (p * h + (uint32) i) * w + (uint32) j;
                out[p] = x[xi];
            }
        }
    }
    @Kernel public static void reordered(KernelBuffer<int32> out, @Extent(w * n * h) KernelBuffer<int32> x,
                                         uint32 n, uint32 h, uint32 w, uint32 i, uint32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) { if (i < h && j < w) { out[p] = x[(p * h + i) * w + j]; } }
    }
    @Kernel public static void computed(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                        uint32 n, uint32 h, uint32 w, uint32 i, uint32 j) {
        uint32 p = KernelThread.globalIdX();
        uint32 w2 = (w * 2) / 2;
        if (p < n) { if (i < h && j < w2) { out[p] = x[(p * h + i) * w + j]; } }
    }
    @Kernel public static void computedOver(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                            uint32 n, uint32 h, uint32 w, uint32 i, uint32 j) {
        uint32 p = KernelThread.globalIdX();
        uint32 w2 = (w * 2 + 2) / 2;
        if (p < n) { if (i < h && j < w2) { out[p] = x[(p * h + i) * w + j]; } }
    }
    @Kernel public static void mixed(KernelBuffer<int32> out, @Extent(n * h * w) KernelBuffer<int32> x,
                                     uint32 n, uint32 h, uint32 w, uint32 i, uint32 j, uint32 other) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) { if (i < h && j < w) { out[p] = x[(p * h + i) * w + j] + x[other]; } }
    }

    // Shaped like the library's pooling: the item's counter is taken apart by `/` and `%`.
    @Kernel public static void pooled(KernelBuffer<int32> out, @Extent(n * c * h * wd) KernelBuffer<int32> x,
                                      uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, int32 pad) {
        uint32 t = KernelThread.globalIdX();
        if (t < n * c * oh * ow) {
            uint32 xx = t % ow;
            uint32 q = t / ow;
            uint32 y = q % oh;
            uint32 p = q / oh;
            int32 ih = (int32) y - pad;
            int32 iw = (int32) xx - pad;
            if (ih >= 0 && ih < (int32) h && iw >= 0 && iw < (int32) wd) {
                uint32 xi = (p * h + (uint32) ih) * wd + (uint32) iw;
                out[t] = x[xi];
            }
        }
    }
    @Kernel public static void pooledUntested(KernelBuffer<int32> out, @Extent(n * c * h * wd) KernelBuffer<int32> x,
                                              uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, int32 pad) {
        uint32 t = KernelThread.globalIdX();
        uint32 xx = t % ow;
        uint32 q = t / ow;
        uint32 y = q % oh;
        uint32 p = q / oh;
        int32 ih = (int32) y - pad;
        int32 iw = (int32) xx - pad;
        if (ih >= 0 && ih < (int32) h && iw >= 0 && iw < (int32) wd) {
            uint32 xi = (p * h + (uint32) ih) * wd + (uint32) iw;
            out[t] = x[xi];
        }
    }
    @Kernel public static void pooledByAnother(KernelBuffer<int32> out, @Extent(n * c * h * wd) KernelBuffer<int32> x,
                                               uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, int32 pad) {
        uint32 t = KernelThread.globalIdX();
        if (t < n * c * oh * ow) {
            uint32 xx = t % ow;
            uint32 q = t / ow;
            uint32 y = q % oh;
            uint32 p = q / h;
            int32 ih = (int32) y - pad;
            int32 iw = (int32) xx - pad;
            if (ih >= 0 && ih < (int32) h && iw >= 0 && iw < (int32) wd) {
                uint32 xi = (p * h + (uint32) ih) * wd + (uint32) iw;
                out[t] = x[xi];
            }
        }
    }
    // `pooled` with nothing stated of `x`.
    @Kernel public static void pooledUnstated(KernelBuffer<int32> out, KernelBuffer<int32> x,
                                              uint32 n, uint32 c, uint32 h, uint32 wd, uint32 oh, uint32 ow, int32 pad) {
        uint32 t = KernelThread.globalIdX();
        if (t < n * c * oh * ow) {
            uint32 xx = t % ow;
            uint32 q = t / ow;
            uint32 y = q % oh;
            uint32 p = q / oh;
            int32 ih = (int32) y - pad;
            int32 iw = (int32) xx - pad;
            if (ih >= 0 && ih < (int32) h && iw >= 0 && iw < (int32) wd) {
                uint32 xi = (p * h + (uint32) ih) * wd + (uint32) iw;
                out[t] = x[xi];
            }
        }
    }
    // A plain map. Vectorized, its accesses are under the kernel's own test, lane by lane, and so are its checks.
    @Kernel public static void mapped(KernelBuffer<int32> out, KernelBuffer<int32> a, KernelBuffer<int32> b, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { out[i] = a[i] + b[i]; }
    }
    @Kernel public static void mappedStated(@Extent(n) KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> a,
                                            @Extent(n) KernelBuffer<int32> b, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { out[i] = a[i] + b[i]; }
    }
    // A kernel generic in its element, as the library's are: its launch finds `E` past the annotations.
    @Kernel public static void generic<E>(@Extent(n) KernelBuffer<E> out, @Extent(n * 1) KernelBuffer<E> a, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { out[i] = a[i]; }
    }
    // The index written in place, casts and a literal in it: unsigned as written, so widened with zeros.
    @Kernel public static void inPlace(KernelBuffer<int32> out, @Extent(n * h * w + 1) KernelBuffer<int32> x,
                                       uint32 n, uint32 h, uint32 w, int32 i, int32 j) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            if (i >= 0 && i < (int32) h && j >= 0 && j < (int32) w) { out[p] = x[(p * h + (uint32) i) * w + (uint32) j + 1]; }
        }
    }
    // Staged through shared memory across a barrier: the block is built in phases, the kernel is shown as written.
    @Kernel @Occupancy(maxThreads = 16)
    public static void staged(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n) {
        Shared<int32> held = shared int32[16];
        uint32 t = KernelThread.x();
        uint32 p = Workgroup.x() * 16 + t;
        int32 v = 0;
        if (p < n) { v = x[p]; }
        held[t] = v;
        Barrier.workgroup();
        if (p < n) { out[p] = held[(t + 1) % 16]; }
    }
    // A signed quotient, tested as the unsigned number it is used as, as the library's backward kernels do.
    @Kernel public static void quotient(KernelBuffer<int32> out, @Extent(n * oh) KernelBuffer<int32> g,
                                        uint32 n, uint32 oh, int32 yn, int32 stride) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            if (yn >= 0 && yn - (yn / stride) * stride == 0 && (uint32) (yn / stride) < oh) {
                uint32 y = (uint32) (yn / stride);
                out[p] = g[p * oh + y];
            }
        }
    }
    // Columns taken two at a time, as the tiled convolution does: a column under half the width, rounded up.
    @Kernel public static void halved(KernelBuffer<int32> out, @Extent(n * w) KernelBuffer<int32> x, uint32 n, uint32 w) {
        uint32 p = KernelThread.globalIdX();
        uint32 up = w + 1;
        uint32 half = up / 2;
        if (p < n * half) {
            uint32 col = p % half;
            uint32 row = p / half;
            out[p] = x[row * w + col];
        }
    }
    // Rounded up past the width: at a width of zero the half is one, and column 0 of nothing would be read.
    @Kernel public static void halvedOver(KernelBuffer<int32> out, @Extent(n * w) KernelBuffer<int32> x, uint32 n, uint32 w) {
        uint32 p = KernelThread.globalIdX();
        uint32 up = w + 2;
        uint32 half = up / 2;
        if (p < n * half) {
            uint32 col = p % half;
            uint32 row = p / half;
            out[p] = x[row * w + col];
        }
    }
    // A remainder by a size nothing shows above zero: on a device a zero divisor gives anything at all.
    @Kernel public static void wrapped(KernelBuffer<int32> out, @Extent(w) KernelBuffer<int32> x, uint32 n, uint32 w) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) { out[p] = x[p % w]; }
    }
    // The example of docs/xpu/README.md, as written there.
    @Kernel
    public static void rowSums(@Extent(rows) KernelBuffer<float32> out,
                               @Extent(rows * cols) KernelBuffer<float32> x,
                               uint32 rows, uint32 cols) {
        uint32 r = KernelThread.globalIdX();
        if (r < rows) {
            float32 acc = 0.0f;
            uint32 c = 0;
            while (c < cols) { acc = acc + x[r * cols + c]; c = c + 1; }
            out[r] = acc;
        }
    }
    // A row taken a chunk at a time: the run is the smaller of what is left and the chunk.
    @Kernel public static void chunked(KernelBuffer<int32> out, @Extent(n * c) KernelBuffer<int32> x,
                                       uint32 n, uint32 c, uint32 chunk) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            int32 acc = 0;
            uint32 c0 = 0;
            while (c0 < c) {
                uint32 cn = c - c0;
                if (cn > chunk) { cn = chunk; }
                uint32 cl = 0;
                while (cl < cn) { acc = acc + x[p * c + c0 + cl]; cl = cl + 1; }
                c0 = c0 + cn;
            }
            out[p] = acc;
        }
    }
    // The run one longer than what is left.
    @Kernel public static void chunkedOver(KernelBuffer<int32> out, @Extent(n * c) KernelBuffer<int32> x,
                                           uint32 n, uint32 c, uint32 chunk) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            int32 acc = 0;
            uint32 c0 = 0;
            while (c0 < c) {
                uint32 cn = c - c0 + 1;
                if (cn > chunk) { cn = chunk; }
                uint32 cl = 0;
                while (cl < cn) { acc = acc + x[p * c + c0 + cl]; cl = cl + 1; }
                c0 = c0 + cn;
            }
            out[p] = acc;
        }
    }
    // A place set under the test the read is under.
    @Kernel public static void gated(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n) {
        uint32 p = KernelThread.globalIdX();
        boolean active = p < n;
        uint32 at = n;
        if (active) { at = p; }
        if (active) { out[p] = x[at]; }
    }
    // The same place read whether or not the test held: it may be `n`.
    @Kernel public static void gatedOpen(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n) {
        uint32 p = KernelThread.globalIdX();
        boolean active = p < n;
        uint32 at = n;
        if (active) { at = p; }
        int32 v = x[at];
        if (active) { out[p] = v; }
    }
    // Four elements at a time.
    @Kernel public static void quads(KernelBuffer<int32> out, @Extent(n * 4) KernelBuffer<int32> x, uint32 n) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            Vector<int32,4> v = x.vload<4>(p * 4);
            out[p] = v.x + v.y + v.z + v.w;
        }
    }
    // One element short of the last four.
    @Kernel public static void quadsShort(KernelBuffer<int32> out, @Extent(n * 4 - 1) KernelBuffer<int32> x, uint32 n) {
        uint32 p = KernelThread.globalIdX();
        if (p < n) {
            Vector<int32,4> v = x.vload<4>(p * 4);
            out[p] = v.x + v.y + v.z + v.w;
        }
    }
    // Tiles of four by four, a workgroup a tile and a thread a column: the tile's place comes from the
    // workgroup's number, which only the stated grid bounds, and the column from the thread's, under the block.
    @Kernel @Occupancy(maxThreads = 4) @Grid(x = (m / 4) * (n / 4))
    public static void tiled(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        uint32 ntiles = n / 4;
        uint32 mi = wg / ntiles;
        uint32 nj = wg - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = 0;
        while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
    }
    // One tile more than the rows have.
    @Kernel @Occupancy(maxThreads = 4) @Grid(x = (m / 4) * (n / 4) + 1)
    public static void tiledOver(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        uint32 ntiles = n / 4;
        uint32 mi = wg / ntiles;
        uint32 nj = wg - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = 0;
        while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
    }
    // The tile from the global thread number over the block's size, as the library's block tiles take it.
    @Kernel @Occupancy(maxThreads = 4) @Grid(x = (m / 4) * (n / 4))
    public static void tiledByThread(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = KernelThread.globalIdX() / 4;
        uint32 ntiles = n / 4;
        uint32 mi = wg / ntiles;
        uint32 nj = wg - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = 0;
        while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
    }
    // A place taken apart from the thread's number by a shift and a mask, as a wave's rows and columns are.
    @Kernel @Occupancy(maxThreads = 32) @Grid(x = n)
    public static void laned(@Extent(n * 32) KernelBuffer<int32> c, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        c[wg * 32 + (t >> 4) * 16 + (t & 15)] = (int32) (t + 1);
    }
    // A block of 64: the shifted part reaches 3, two rows past the 32 a workgroup has.
    @Kernel @Occupancy(maxThreads = 64) @Grid(x = n)
    public static void lanedWide(@Extent(n * 32) KernelBuffer<int32> c, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        c[wg * 32 + (t >> 4) * 16 + (t & 15)] = (int32) (t + 1);
    }
    // No grid stated: the workgroup's number is under nothing.
    @Kernel @Occupancy(maxThreads = 4)
    public static void tiledAnyGrid(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        uint32 ntiles = n / 4;
        uint32 mi = wg / ntiles;
        uint32 nj = wg - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = 0;
        while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
    }
    // No block declared: a thread's number is under nothing.
    @Kernel @Grid(x = (m / 4) * (n / 4))
    public static void tiledAnyBlock(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n) {
        uint32 t = KernelThread.x();
        uint32 wg = Workgroup.x();
        uint32 ntiles = n / 4;
        uint32 mi = wg / ntiles;
        uint32 nj = wg - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = 0;
        while (r < 4) { c[(m0 + r) * n + n0 + t] = (int32) (wg + 1); r = r + 1; }
    }
    // Ragged tiles of four by four in planes, a plane a slice of the grid: a whole tile is stored four wide
    // under `m0 + 4 <= m`, an edge tile element by element under its own tests.
    @Kernel @Occupancy(maxThreads = 4) @Grid(x = ((m + 3) / 4) * ((n + 3) / 4) * slices)
    public static void planed(@Extent(slices * m * n) KernelBuffer<int32> c, uint32 m, uint32 n, uint32 slices) {
        uint32 t = KernelThread.x();
        uint32 ntiles = (n + 3) / 4;
        uint32 tilesAll = ((m + 3) / 4) * ntiles;
        uint32 sp = Workgroup.x() / tilesAll;
        uint32 wid = Workgroup.x() - sp * tilesAll;
        uint32 plane = sp * m * n;
        uint32 mi = wid / ntiles;
        uint32 nj = wid - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = m0 + t;
        int32 v = (int32) (Workgroup.x() + 1);
        if (m0 + 4 <= m && n0 + 4 <= n) { c.vstore(plane + r * n + n0, heap Vector<int32,4>(v, v, v, v)); }
        else {
            uint32 j = 0;
            while (j < 4) {
                uint32 q = n0 + j;
                if (r < m && q < n) { c[plane + r * n + q] = v; }
                j = j + 1;
            }
        }
    }
    // The whole tile's test leaves out its columns: the four-wide store may pass a row's end.
    @Kernel @Occupancy(maxThreads = 4) @Grid(x = ((m + 3) / 4) * ((n + 3) / 4) * slices)
    public static void planedOpen(@Extent(slices * m * n) KernelBuffer<int32> c, uint32 m, uint32 n, uint32 slices) {
        uint32 t = KernelThread.x();
        uint32 ntiles = (n + 3) / 4;
        uint32 tilesAll = ((m + 3) / 4) * ntiles;
        uint32 sp = Workgroup.x() / tilesAll;
        uint32 wid = Workgroup.x() - sp * tilesAll;
        uint32 plane = sp * m * n;
        uint32 mi = wid / ntiles;
        uint32 nj = wid - mi * ntiles;
        uint32 m0 = mi * 4;
        uint32 n0 = nj * 4;
        uint32 r = m0 + t;
        int32 v = (int32) (Workgroup.x() + 1);
        if (m0 + 4 <= m) { c.vstore(plane + r * n + n0, heap Vector<int32,4>(v, v, v, v)); }
        else {
            uint32 j = 0;
            while (j < 4) {
                uint32 q = n0 + j;
                if (r < m && q < n) { c[plane + r * n + q] = v; }
                j = j + 1;
            }
        }
    }
    // A place tested four from the end. As an eighth of something `at + 4` cannot wrap, and the test bounds `at`.
    @Kernel public static void eighth(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 from) {
        uint32 g = KernelThread.globalIdX();
        uint32 at = from / 8;
        if (g == 0 && at + 4 <= n) { Vector<int32,4> v = x.vload<4>(at); out[0] = v.x + v.w; }
    }
    // The place handed in whole: `at + 4` may wrap to a small number, and then the test says nothing of `at`.
    @Kernel public static void handed(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 at) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && at + 4 <= n) { Vector<int32,4> v = x.vload<4>(at); out[0] = v.x + v.w; }
    }
    // A column tested as a sum and placed term by term: worked out at one width, both wrap together.
    @Kernel public static void summed(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n, uint32 r, uint32 q0, uint32 qd) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < m && q0 + qd < n) { c[r * n + q0 + qd] = 7; }
    }
    // The tested sum times the rows, term by term.
    @Kernel public static void summedTimes(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n, uint32 r, uint32 q0, uint32 qd) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < m && q0 + qd < n) { c[q0 * m + qd * m + r] = 7; }
    }
    // The same test with the place summed after widening: the test's sum may wrap where the place does not.
    @Kernel public static void summedWide(@Extent(m * n) KernelBuffer<int32> c, uint32 m, uint32 n, uint32 r, uint32 q0, uint32 qd) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < m && q0 + qd < n) { c[(int64) (r * n) + (int64) q0 + (int64) qd] = 7; }
    }
    @Device static int32 none() { return 0; }
    // A write behind a test that is never true in this kernel is not one of its accesses.
    @Kernel public static void never(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            if (M.none() == 1) { x[n + i] = 1; }
            if (i < n) { x[i] = 5; }
        }
    }
    // A place with bits cleared is at most the place; with bits set it may be past it.
    @Kernel public static void rounded(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, int32 up) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && i < n) {
            if (up == 0) { x[i & 4294967292] = 3; }
        }
    }
    @Kernel public static void roundedUp(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, int32 up) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && i < n) {
            if (up == 0) { x[i & 4294967292] = 3; }
            if (up == 1) { x[i | 3] = 3; }
        }
    }
    // The test that is never true joined to one that may be: still never reached.
    @Kernel public static void neverBoth(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            if (M.none() == 1 && i < n) { x[n + i] = 1; }
            if (i < n) { x[i] = 5; }
        }
    }
    // The same with the test handed in: it may be true.
    @Kernel public static void sometimes(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, int32 which) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            if (which == 1) { x[n + i] = 1; }
            if (i < n) { x[i] = 5; }
        }
    }
    // A slab chosen by turning: its place, plus a turn that is none or a remainder, taken back by the count once past it.
    @Kernel public static void turned(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, uint32 w, int32 turn) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && n > 0 && i < n) {
            uint32 r = 0;
            if (turn == 1) { r = w % n; }
            uint32 s = i + r;
            if (s >= n) { s = s - n; }
            x[s] = 9;
        }
    }
    // The turn handed in whole: taken back once, the place may still be past the count.
    @Kernel public static void turnedOpen(@Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, uint32 w, int32 turn) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && n > 0 && i < n) {
            uint32 r = 0;
            if (turn == 1) { r = w; }
            uint32 s = i + r;
            if (s >= n) { s = s - n; }
            x[s] = 9;
        }
    }
    // Slabs of four counted between two places in order: with one or more the first fits, and each is under the end.
    @Kernel public static void slabbed(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 end) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && end <= n && beg < end) {
            uint32 slabs = (end - beg) / 4;
            if (slabs > 0) {
                Vector<int32,4> first = x.vload<4>(beg);
                int32 acc = first.x + first.w;
                uint32 s = 0;
                while (s < slabs) { Vector<int32,4> v = x.vload<4>(beg + 4 * s); acc = acc + v.x + v.w; s = s + 1; }
                out[0] = acc;
            }
        }
    }
    // The places not tested in order: their difference may wrap, and its count says nothing of them.
    @Kernel public static void slabbedOpen(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 end) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && end <= n) {
            uint32 slabs = (end - beg) / 4;
            if (slabs > 0) { Vector<int32,4> first = x.vload<4>(beg); out[0] = first.x + first.w; }
        }
    }
    // A chunk from a place, cut off at the end, in slabs of four: each bound of the place and of the end leads to the other.
    @Kernel public static void cutOff(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        if (g == 0 && beg < end) {
            uint32 slabs = (end - beg) / 4;
            if (slabs > 0) { Vector<int32,4> first = x.vload<4>(beg); out[0] = first.x + first.w; }
        }
    }
    // The same read one further on: nothing shows it, and the search for it has to end.
    @Kernel public static void cutOffOver(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        if (g == 0 && beg < end) {
            uint32 slabs = (end - beg) / 4;
            if (slabs > 0) { Vector<int32,4> first = x.vload<4>(beg + 1); out[0] = first.x + first.w; }
        }
    }
    // A chunk cut off at the end and rounded down to whole fours from its place, walked four at a time: a step
    // tested under the rounded end is a whole step under it.
    @Kernel public static void stepped(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        boolean wide = g == 0 && beg < end;
        uint32 full = beg;
        if (wide) { full = beg + ((end - beg) / 4) * 4; }
        uint32 k0 = beg;
        if (full > beg) {
            Vector<int32,4> first = x.vload<4>(beg);
            int32 acc = first.x + first.w;
            while (k0 < full) {
                uint32 next = k0 + 4;
                boolean more = next < full;
                if (more) { Vector<int32,4> v = x.vload<4>(next); acc = acc + v.x + v.w; }
                k0 = next;
            }
            out[0] = acc;
        }
    }
    // The end rounded down to whole twos: a step of four under it may be two short of four.
    @Kernel public static void steppedOdd(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        boolean wide = g == 0 && beg < end;
        uint32 full = beg;
        if (wide) { full = beg + ((end - beg) / 2) * 2; }
        uint32 k0 = beg;
        if (full > beg + 2) {
            int32 acc = 0;
            while (k0 < full) {
                uint32 next = k0 + 4;
                boolean more = next < full;
                if (more) { Vector<int32,4> v = x.vload<4>(next); acc = acc + v.x + v.w; }
                k0 = next;
            }
            out[0] = acc;
        }
    }
    // The same walk with each step turned by a whole number of fours under the count and taken back past the end.
    @Kernel public static void rolled(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk, uint32 w) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        boolean wide = g == 0 && beg < end;
        uint32 full = beg;
        if (wide) { full = beg + ((end - beg) / 4) * 4; }
        uint32 k0 = beg;
        uint32 slabs = (full - beg) / 4;
        uint32 turn = 0;
        if (slabs > 0 && chunk >= n) { turn = (w % slabs) * 4; }
        if (full > beg) {
            Vector<int32,4> first = x.vload<4>(beg + turn);
            int32 acc = first.x + first.w;
            while (k0 < full) {
                uint32 next = k0 + 4;
                boolean more = next < full;
                uint32 kn = next + turn;
                if (kn >= full) { kn = kn - (full - beg); }
                if (more) { Vector<int32,4> v = x.vload<4>(kn); acc = acc + v.x + v.w; }
                k0 = next;
            }
            out[0] = acc;
        }
    }
    // A turn of up to the whole count: the first read may start at the rounded end.
    @Kernel public static void rolledOver(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk, uint32 w) {
        uint32 g = KernelThread.globalIdX();
        uint32 end = beg + chunk;
        if (end > n) { end = n; }
        boolean wide = g == 0 && beg < end;
        uint32 full = beg;
        if (wide) { full = beg + ((end - beg) / 4) * 4; }
        uint32 slabs = (full - beg) / 4;
        uint32 turn = 0;
        if (slabs > 0 && chunk >= n) { turn = (w % (slabs + 1)) * 4; }
        if (full > beg) {
            Vector<int32,4> first = x.vload<4>(beg + turn);
            out[0] = first.x + first.w;
        }
    }
    // A place only the wide way tests, read where the end is past the start: the end is then the wide way's.
    @Kernel public static void cameWide(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, uint32 beg, uint32 end) {
        uint32 g = KernelThread.globalIdX();
        boolean wide = g == 0 && beg < end && i < n;
        uint32 full = beg;
        if (wide) { full = end; }
        if (full > beg) { out[0] = x[i]; }
    }
    // Read where the end is at or past the start: either way may have been taken.
    @Kernel public static void cameEither(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 i, uint32 beg, uint32 end) {
        uint32 g = KernelThread.globalIdX();
        boolean wide = g == 0 && beg < end && i < n;
        uint32 full = beg;
        if (wide) { full = end; }
        if (full >= beg) { out[0] = x[i]; }
    }
    // A 64-bit place stepped from a widened start, its step added and tested, signed, against a widened end.
    @Kernel public static void wideStep(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            uint32 last = beg + chunk;
            if (last > n) { last = n; }
            int64 k = (int64) beg;
            int64 end = (int64) last;
            int32 acc = 0;
            while (k + 4L <= end) {
                acc = acc + x[(uint32) k] + x[(uint32) (k + 3L)];
                k = k + 4L;
            }
            if (k < end) { acc = acc + x[(uint32) k]; }
            out[0] = acc;
        }
    }
    // The same walk reading the element after its tested step.
    @Kernel public static void wideStepOver(KernelBuffer<int32> out, @Extent(n) KernelBuffer<int32> x, uint32 n, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            uint32 last = beg + chunk;
            if (last > n) { last = n; }
            int64 k = (int64) beg;
            int64 end = (int64) last;
            int32 acc = 0;
            while (k + 4L <= end) {
                acc = acc + x[(uint32) (k + 4L)];
                k = k + 4L;
            }
            out[0] = acc;
        }
    }
    // Value `k` of row `r`, sixteen values to a block of four elements: the block by a signed 64-bit division,
    // then an element of it.
    @Kernel public static void blocked(KernelBuffer<int32> out, @Extent(rows * units * 4) KernelBuffer<int32> x, uint32 rows, uint32 units, uint32 r, uint32 k) {
        uint32 g = KernelThread.globalIdX();
        uint32 cols = units * 16;
        if (g == 0 && r < rows && k < cols) {
            int64 i = (int64) (r * cols + k);
            int64 blk = i / 16L;
            uint32 in = (uint32) (i - blk * 16L);
            int64 at = blk * 4L;
            out[0] = x[at] + x[at + (int64) (in >> 2)];
        }
    }
    // The same with the element counted in twos: up to the eighth of a block of four.
    @Kernel public static void blockedOver(KernelBuffer<int32> out, @Extent(rows * units * 4) KernelBuffer<int32> x, uint32 rows, uint32 units, uint32 r, uint32 k) {
        uint32 g = KernelThread.globalIdX();
        uint32 cols = units * 16;
        if (g == 0 && r < rows && k < cols) {
            int64 i = (int64) (r * cols + k);
            int64 blk = i / 16L;
            uint32 in = (uint32) (i - blk * 16L);
            int64 at = blk * 4L;
            out[0] = x[at] + x[at + (int64) (in >> 1)];
        }
    }
    // Row `r`'s values walked in fours by a 64-bit place to an end cut at the row, sixteen values to a block of
    // four elements: the block is the row's first and the place divided.
    @Kernel public static void blockRow(KernelBuffer<int32> out, @Extent(rows * units * 4) KernelBuffer<int32> x, uint32 rows, uint32 units, uint32 r, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 cols = units * 16;
        if (g == 0 && r < rows) {
            uint32 last = beg + chunk;
            if (last > cols) { last = cols; }
            int64 k = (int64) beg;
            int64 end = (int64) last;
            int32 acc = 0;
            while (k + 4L <= end) {
                uint32 i = (uint32) k;
                uint32 u = i / 16;
                uint32 in = i - (i / 16) * 16;
                int64 at = (int64) (r * units + u) * 4L;
                acc = acc + x[at] + x[at + (int64) (in >> 2)];
                k = k + 4L;
            }
            out[0] = acc;
        }
    }
    // The same walk with the block rounded up: the one after the last for a place past a block's start.
    @Kernel public static void blockRowOver(KernelBuffer<int32> out, @Extent(rows * units * 4) KernelBuffer<int32> x, uint32 rows, uint32 units, uint32 r, uint32 beg, uint32 chunk) {
        uint32 g = KernelThread.globalIdX();
        uint32 cols = units * 16;
        if (g == 0 && r < rows) {
            uint32 last = beg + chunk;
            if (last > cols) { last = cols; }
            int64 k = (int64) beg;
            int64 end = (int64) last;
            int32 acc = 0;
            while (k + 4L <= end) {
                uint32 i = (uint32) k;
                uint32 u = (i + 15) / 16;
                uint32 in = i - (i / 16) * 16;
                int64 at = (int64) (r * units + u) * 4L;
                acc = acc + x[at] + x[at + (int64) (in >> 2)];
                k = k + 4L;
            }
            out[0] = acc;
        }
    }
    // Up to three columns `stride` apart, each `rows` long, unrolled, each under a test of the count.
    @Kernel public static void columns(KernelBuffer<int32> out, @Extent((n - 1) * stride + rows) KernelBuffer<int32> x, uint32 n, uint32 stride, uint32 rows, uint32 r) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < rows && n > 0) {
            int32 acc = x[r];
            if (n > 1) { acc = acc + x[stride + r]; }
            if (n > 2) { acc = acc + x[2 * stride + r]; }
            out[0] = acc;
        }
    }
    // The same with the third column read where two are tested.
    @Kernel public static void columnsOver(KernelBuffer<int32> out, @Extent((n - 1) * stride + rows) KernelBuffer<int32> x, uint32 n, uint32 stride, uint32 rows, uint32 r) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < rows && n > 0) {
            int32 acc = x[r];
            if (n > 1) { acc = acc + x[stride + r] + x[2 * stride + r]; }
            out[0] = acc;
        }
    }
    // Two columns read together, the second's offset held to the last column's by a test.
    @Kernel public static void pairs(KernelBuffer<int32> out, @Extent((n - 1) * stride + rows) KernelBuffer<int32> x, uint32 n, uint32 stride, uint32 rows, uint32 r) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < rows && n > 0) {
            uint64 st = (uint64) stride;
            uint64 last = (uint64) (n - 1) * st;
            uint64 o1 = st;
            if (o1 > last) { o1 = last; }
            out[0] = x[(int64) r] + x[(int64) o1 + (int64) r];
        }
    }
    // The same with the offset held to one column past the last.
    @Kernel public static void pairsOver(KernelBuffer<int32> out, @Extent((n - 1) * stride + rows) KernelBuffer<int32> x, uint32 n, uint32 stride, uint32 rows, uint32 r) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < rows && n > 0) {
            uint64 st = (uint64) stride;
            uint64 last = (uint64) n * st;
            uint64 o1 = st;
            if (o1 > last) { o1 = last; }
            out[0] = x[(int64) r] + x[(int64) o1 + (int64) r];
        }
    }
    // `pairs` with no test of the count: at none, one less wraps and the offset is held to nothing.
    @Kernel public static void pairsUntested(KernelBuffer<int32> out, @Extent((n - 1) * stride + rows) KernelBuffer<int32> x, uint32 n, uint32 stride, uint32 rows, uint32 r) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0 && r < rows) {
            uint64 st = (uint64) stride;
            uint64 last = (uint64) (n - 1) * st;
            uint64 o1 = st;
            if (o1 > last) { o1 = last; }
            out[0] = x[(int64) r] + x[(int64) o1 + (int64) r];
        }
    }
    // Every `p0`-th element from `p1`, `len` of them.
    @Kernel public static void strided(KernelBuffer<int32> out, @Extent(p1 + (len - 1) * p0 + 1) KernelBuffer<int32> x,
                                       uint32 p0, uint32 p1, uint32 len) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            int32 acc = 0;
            uint32 i = 0;
            while (i < len) { acc = acc + x[p1 + i * p0]; i = i + 1; }
            out[0] = acc;
        }
    }
    @Kernel public static void stridedLoose(KernelBuffer<int32> out, @Extent(p1 + (len - 1) * p0 + 1) KernelBuffer<int32> x,
                                            uint32 p0, uint32 p1, uint32 len) {
        uint32 g = KernelThread.globalIdX();
        if (g == 0) {
            int32 acc = 0;
            uint32 i = 0;
            while (i <= len) { acc = acc + x[p1 + i * p0]; i = i + 1; }
            out[0] = acc;
        }
    }

    static int32 said(XpuLaunchException e, String a, String b, String c) {
        String m = e.getMessage();
        System.stderr.println(m);
        int32 r = 1;
        if (m.contains(a)) { r = r + 2; }
        if (m.contains(b)) { r = r + 4; }
        if (m.contains(c)) { r = r + 8; }
        return r;
    }
    /** A buffer of `count` elements, element e holding e. */
    static #KernelBuffer<int32> counting(int64 count) {
        int32[] v = heap int32[count];
        for (int64 e = 0; e < count; ++e) { v[e] = (int32) e; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) count);
        b.upload(v);
        return #b;
    }
    static int32 last(KernelBuffer<int32> out) {
        int32[] v = heap int32[4];
        out.download(v);
        return v[3];
    }

    // n = 4 planes of h = 3 by w = 5: 60 stated, of a buffer of 80. Each launch gives the last plane's value.
    public static int32 testedAt(uint32 i, uint32 j) {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { tested.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5, i, j); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'tested'"); }
        return M.last(out);
    }
    public static int32 loopedSum() {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { looped.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'looped'"); }
        return M.last(out);
    }
    public static int32 looseAt(uint32 i, uint32 j) {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { loose.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5, i, j); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'loose'"); }
        return M.last(out);
    }
    public static int32 signedBothAt(int32 i, int32 j) {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { signedBoth.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5, i, j); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'signedBoth'"); }
        return M.last(out);
    }
    public static int32 signedAboveAt(int32 i, int32 j) {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { signedAbove.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5, i, j); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'signedAbove'"); }
        return M.last(out);
    }
    // n = 1, c = 2 planes of h = 3 by wd = 4: 24 stated, of a buffer of 40. Gives out's last element.
    public static int32 pooledWith(int32 pad) {
        KernelBuffer<int32> x #= M.counting(40);
        KernelBuffer<int32> out #= M.counting(24);
        KernelStream s #= KernelStream.current();
        try { pooled.launch(s, grid: [1], block: [24])(out, x, 1, 2, 3, 4, 3, 4, pad); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'pooled'"); }
        int32[] v = heap int32[24];
        out.download(v);
        return v[23];
    }
    // 2, 5, 8, 11, 14 of a buffer of `have`: the extent is 15.
    public static int32 stridedSum(int64 have, uint32 len) {
        KernelBuffer<int32> x #= M.counting(have);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { strided.launch(s, grid: [1], block: [1])(out, x, 3, 2, len); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "parameter 'x'", "@Extent", "'strided'"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    public static int32 stridedLooseSum() {
        KernelBuffer<int32> x #= M.counting(32);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { stridedLoose.launch(s, grid: [1], block: [1])(out, x, 3, 2, 5); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'stridedLoose'"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // No elements at all: a stride of 3 from 0 and a count of zero state 0 - 3 + 1, taken as none.
    public static int32 stridedOfNone() {
        KernelBuffer<int32> whole #= M.counting(8);
        KernelBuffer<int32> x #= whole.slice((uint64) 4, (uint64) 0);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { strided.launch(s, grid: [1], block: [1])(out, x, 3, 0, 0); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "parameter 'x'", "@Extent", "'strided'"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    public static int32 genericLast() {
        KernelBuffer<int32> a #= M.counting(4);
        KernelBuffer<int32> out #= heap KernelBuffer<int32>((uint64) 4);
        KernelStream s #= KernelStream.current();
        try { generic.launch(s, grid: [1], block: [4])(out, a, 4); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument", "states", "'generic'"); }
        return M.last(out);
    }
    public static int32 stagedLast() {
        KernelBuffer<int32> x #= M.counting(32);
        KernelBuffer<int32> out #= M.counting(16);
        KernelStream s #= KernelStream.current();
        try { staged.launch(s, grid: [1], block: [16])(out, x, 16); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'staged'"); }
        int32[] v = heap int32[16];
        out.download(v);
        return v[3] * 100 + v[15];
    }
    // Four rows of five, element e holding e: the last row is 15 to 19.
    public static int32 rowSumsLast() {
        float32[] v = heap float32[20];
        for (int64 e = 0; e < 20; ++e) { v[e] = (float32) e; }
        KernelBuffer<float32> x #= heap KernelBuffer<float32>((uint64) 20);
        x.upload(v);
        KernelBuffer<float32> out #= heap KernelBuffer<float32>((uint64) 4);
        KernelStream s #= KernelStream.current();
        try { rowSums.launch(s, grid: [1], block: [4])(out, x, 4, 5); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument", "states", "'rowSums'"); }
        float32[] got = heap float32[4];
        out.download(got);
        return (int32) got[3];
    }
    // Four rows of five in chunks of two: the last row is 15 to 19.
    public static int32 chunkedLast() {
        KernelBuffer<int32> x #= M.counting(32);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { chunked.launch(s, grid: [1], block: [4])(out, x, 4, 5, 2); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument", "states", "'chunked'"); }
        return M.last(out);
    }
    public static int32 gatedLast() {
        KernelBuffer<int32> x #= M.counting(8);
        KernelBuffer<int32> out #= heap KernelBuffer<int32>((uint64) 4);
        KernelStream s #= KernelStream.current();
        try { gated.launch(s, grid: [1], block: [8])(out, x, 4); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument", "states", "'gated'"); }
        return M.last(out);
    }
    public static int32 quadsLast() {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { quads.launch(s, grid: [1], block: [4])(out, x, 4); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument", "states", "'quads'"); }
        return M.last(out);
    }
    static #KernelBuffer<int32> zeros(int64 count) {
        int32[] v = heap int32[count];
        for (int64 e = 0; e < count; ++e) { v[e] = 0; }
        KernelBuffer<int32> b = heap KernelBuffer<int32>((uint64) count);
        b.upload(v);
        return #b;
    }
    // Eight by eight in four tiles: the last element is tile 3's, the first tile 0's, each tile's number plus one.
    public static int32 tiledEnds() {
        KernelBuffer<int32> c #= M.zeros(96);
        KernelStream s #= KernelStream.current();
        try { tiled.launch(s, grid: [4], block: [4])(c, 8, 8); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "'tiled'"); }
        int32[] v = heap int32[96];
        c.download(v);
        return v[63] * 10 + v[0] + 1000 * v[64];
    }
    // The fifth tile is rows 8 to 11 of 8: past the extent, inside the buffer of 96.
    public static int32 tiledOverEnds() {
        KernelBuffer<int32> c #= M.zeros(96);
        KernelStream s #= KernelStream.current();
        try { tiledOver.launch(s, grid: [5], block: [4])(c, 8, 8); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "'tiledOver'"); }
        int32[] v = heap int32[96];
        c.download(v);
        return v[63] * 10 + v[0] + 1000 * v[64];
    }
    // Two planes of 6 by 10 in a buffer of 128: twelve tiles, the last two rows and the last two columns ragged.
    public static int32 planedEnds() {
        KernelBuffer<int32> c #= M.zeros(128);
        KernelStream s #= KernelStream.current();
        try { planed.launch(s, grid: [12], block: [4])(c, 6, 10, 2); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "'planed'"); }
        int32[] v = heap int32[128];
        c.download(v);
        return v[0] + 10 * v[59] + 100 * v[119] + 10000 * v[120];
    }
    // Eight stated of sixteen, read four wide at `from / 8`.
    public static int32 eighthAt(uint32 from) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { eighth.launch(s, grid: [1], block: [4])(out, x, 8, from); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'eighth'"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Three rows of four over twelve counted: elements 9 and 11 after a write at row 2, column `q0 + qd`.
    public static int32 summedAt(int32 which, uint32 q0, uint32 qd) {
        KernelBuffer<int32> c #= M.counting(12);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { summed.launch(s, grid: [1], block: [4])(c, 3, 4, 2, q0, qd); }
            if (which == 1) { summedWide.launch(s, grid: [1], block: [4])(c, 3, 4, 2, q0, qd); }
            if (which == 2) { summedTimes.launch(s, grid: [1], block: [4])(c, 3, 4, 2, q0, qd); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "'summedWide'"); }
        int32[] v = heap int32[12];
        c.download(v);
        return v[9] + 100 * v[11];
    }
    // Eight counted: element `i` after `never` (0) or `sometimes` with its test off (1) or on (2).
    public static int32 neverAt(int32 which, uint32 i) {
        KernelBuffer<int32> x #= M.counting(8);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { never.launch(s, grid: [1], block: [4])(x, 8, i); }
            if (which == 1) { sometimes.launch(s, grid: [1], block: [4])(x, 8, i, 0); }
            if (which == 2) { sometimes.launch(s, grid: [1], block: [4])(x, 8, i, 1); }
            if (which == 3) { neverBoth.launch(s, grid: [1], block: [4])(x, 8, i); }
            if (which == 4) { rounded.launch(s, grid: [1], block: [4])(x, 6, i, 0); }
            if (which == 5) { roundedUp.launch(s, grid: [1], block: [4])(x, 6, i, 1); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "refused"); }
        int32[] v = heap int32[8];
        x.download(v);
        return v[i];
    }
    // Eight zeros: where the nine landed after `turned` (0) or `turnedOpen` (1) from place `i` with turn `w`.
    public static int32 turnedAt(int32 which, uint32 i, uint32 w) {
        KernelBuffer<int32> x #= M.zeros(8);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { turned.launch(s, grid: [1], block: [4])(x, 8, i, w, 1); }
            if (which == 1) { turnedOpen.launch(s, grid: [1], block: [4])(x, 8, i, w, 1); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "refused"); }
        int32[] v = heap int32[8];
        x.download(v);
        int32 at = 0 - 1;
        for (int32 e = 0; e < 8; ++e) { if (v[e] == 9) { at = e; } }
        return at;
    }
    // Sixteen counted, twelve stated: `slabbed` (0) or `slabbedOpen` (1) between `beg` and `end`; `cutOff` (2) or
    // `cutOffOver` (3) from `beg` for a chunk of `end`.
    public static int32 slabbedAt(int32 which, uint32 beg, uint32 end) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { slabbed.launch(s, grid: [1], block: [4])(out, x, 12, beg, end); }
            if (which == 1) { slabbedOpen.launch(s, grid: [1], block: [4])(out, x, 12, beg, end); }
            if (which == 2) { cutOff.launch(s, grid: [1], block: [4])(out, x, 12, beg, end); }
            if (which == 3) { cutOffOver.launch(s, grid: [1], block: [4])(out, x, 12, beg, end); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Sixteen counted, twelve stated: `stepped` (0), `steppedOdd` (1), `rolled` (2) or `rolledOver` (3) from `beg`
    // for `chunk`, turned by `w`.
    public static int32 steppedAt(int32 which, uint32 beg, uint32 chunk, uint32 w) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { stepped.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk); }
            if (which == 1) { steppedOdd.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk); }
            if (which == 2) { rolled.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk, w); }
            if (which == 3) { rolledOver.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk, w); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Sixteen counted, twelve stated: element `i` through `cameWide` (0) or `cameEither` (1), from one to two.
    public static int32 cameAt(int32 which, uint32 i) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { cameWide.launch(s, grid: [1], block: [4])(out, x, 12, i, 1, 2); }
            if (which == 1) { cameEither.launch(s, grid: [1], block: [4])(out, x, 12, i, 1, 2); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Sixteen counted, twelve stated: `wideStep` (0) or `wideStepOver` (1) from `beg` for `chunk`.
    public static int32 wideStepAt(int32 which, uint32 beg, uint32 chunk) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { wideStep.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk); }
            if (which == 1) { wideStepOver.launch(s, grid: [1], block: [4])(out, x, 12, beg, chunk); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Twelve counted, `n` columns four apart and four long stated: row `r` of each through `columns` (0),
    // `columnsOver` (1), `pairs` (2), `pairsOver` (3) or `pairsUntested` (4).
    public static int32 columnsAt(int32 which, uint32 n, uint32 r) {
        KernelBuffer<int32> x #= M.counting(12);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { columns.launch(s, grid: [1], block: [4])(out, x, n, 4, 4, r); }
            if (which == 1) { columnsOver.launch(s, grid: [1], block: [4])(out, x, n, 4, 4, r); }
            if (which == 2) { pairs.launch(s, grid: [1], block: [4])(out, x, n, 4, 4, r); }
            if (which == 3) { pairsOver.launch(s, grid: [1], block: [4])(out, x, n, 4, 4, r); }
            if (which == 4) { pairsUntested.launch(s, grid: [1], block: [4])(out, x, n, 4, 4, r); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Sixteen counted, one row of three blocks stated (twelve): row `r` from value `beg` for `chunk` through
    // `blockRow` (0) or `blockRowOver` (1).
    public static int32 blockRowAt(int32 which, uint32 r, uint32 beg, uint32 chunk) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { blockRow.launch(s, grid: [1], block: [4])(out, x, 1, 3, r, beg, chunk); }
            if (which == 1) { blockRowOver.launch(s, grid: [1], block: [4])(out, x, 1, 3, r, beg, chunk); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Sixteen counted, one row of three blocks stated (twelve): value `k` of row `r` through `blocked` (0) or
    // `blockedOver` (1).
    public static int32 blockedAt(int32 which, uint32 r, uint32 k) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.zeros(4);
        KernelStream s #= KernelStream.current();
        try {
            if (which == 0) { blocked.launch(s, grid: [1], block: [4])(out, x, 1, 3, r, k); }
            if (which == 1) { blockedOver.launch(s, grid: [1], block: [4])(out, x, 1, 3, r, k); }
            s.sync();
        } catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "refused"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    public static int32 handedAt(uint32 at) {
        KernelBuffer<int32> x #= M.counting(16);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { handed.launch(s, grid: [1], block: [4])(out, x, 8, at); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'handed'"); }
        int32[] v = heap int32[4];
        out.download(v);
        return v[0];
    }
    // Two workgroups of 32: the last element is thread 31's.
    public static int32 lanedLast() {
        KernelBuffer<int32> c #= M.zeros(96);
        KernelStream s #= KernelStream.current();
        try { laned.launch(s, grid: [2], block: [32])(c, 2); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 0", "states", "'laned'"); }
        int32[] v = heap int32[96];
        c.download(v);
        return v[63] * 100 + v[32] + 1000 * v[64];
    }
    public static int32 mixedAt(uint32 other) {
        KernelBuffer<int32> x #= M.counting(80);
        KernelBuffer<int32> out #= M.counting(4);
        KernelStream s #= KernelStream.current();
        try { mixed.launch(s, grid: [1], block: [4])(out, x, 4, 3, 5, 1, 2, other); s.sync(); }
        catch (XpuLaunchException e) { return 0 - M.said(e, "argument 1", "states", "'mixed'"); }
        return M.last(out);
    }
}
)CJ";

// How many checks the cpu block of `kernel` holds on its argument `argument`.
unsigned checksOn(const std::string& kernel, unsigned argument) {
    static std::string all;
    if (all.empty()) {
        Compiler compiler;
        auto module = compileForInspection(compiler, kRows);
        std::vector<MethodPtr> kernels;
        for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
            if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
        llvm::LLVMContext ctx;
        llvm::Module host("xpu_extent_proof_host", ctx);
        cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", nullptr);
        llvm::raw_string_ostream os(all);
        for (llvm::Function& f : host)
            if (f.getName().starts_with("__cajeta_xpu_cpu_block.")) f.print(os);
    }
    const size_t from = all.find("@__cajeta_xpu_cpu_block.test.M." + kernel + "(");
    if (from == std::string::npos) return ~0u;
    const size_t to = all.find("\n}\n", from);
    const std::string body = all.substr(from, to - from);
    unsigned n = 0;
    for (const char* fault : {"@__cajeta_xpu_cpu_extent_fault(i32 ", "@__cajeta_xpu_cpu_bounds_fault(i32 "}) {
        const std::string call = std::string(fault) + std::to_string(argument) + ",";
        for (size_t at = body.find(call); at != std::string::npos; at = body.find(call, at + 1)) ++n;
    }
    return n;
}

// The buffers the cpu build of `kernel` lists as unstated and checked at each access, as "a,b".
std::string unstatedOf(const std::string& kernel) {
    static std::vector<cajeta::xpu::KernelManifest> all;
    if (all.empty()) {
        Compiler compiler;
        auto module = compileForInspection(compiler, kRows);
        std::vector<MethodPtr> kernels;
        for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
            if (m && cajeta::xpu::isKernel(*m)) kernels.push_back(m);
        llvm::LLVMContext ctx;
        llvm::Module host("xpu_extent_unstated_host", ctx);
        cajeta::xpu::cpu::emitKernelRegistration(kernels, host, "", &all);
    }
    for (const cajeta::xpu::KernelManifest& m : all) {
        if (m.kernel != "test.M." + kernel) continue;
        std::string out;
        for (auto& u : m.unstated) out += (out.empty() ? "" : ",") + u.param + (u.checks ? "" : "?");
        return out;
    }
    return "no manifest";
}

class XpuKernelExtentProof : public ::testing::Test {
protected:
    static std::unique_ptr<CajetaJit> jit;
    static void SetUpTestSuite() {
        CajetaJit::Options o;
        o.xpuBackends = {cajeta::xpu::Backend::Cpu};
        jit = CajetaJit::compile(kRows, "test.M", o);
    }
    static void TearDownTestSuite() { jit.reset(); }
    template <typename... A> static int32_t run(const char* name, A... a) {
        return jit->lookup<int32_t (*)(A...)>(name)(a...);
    }
};
std::unique_ptr<CajetaJit> XpuKernelExtentProof::jit;

// What a refusal of `x`, argument 1, by its stated extent reads as: 1 + 2 + 4 + 8, negated.
const int32_t kRefused = -15;
const int32_t kRefusedOfArgument0 = -15;

} // namespace

// 5.1: each part under its size by a test the access is inside.
TEST_F(XpuKernelExtentProof, aRowMajorIndexWithTestedPartsNeedsNoCheck) {
    EXPECT_EQ(checksOn("tested", 1), 0u);
    EXPECT_GT(checksOn("tested", 0), 0u) << "the output buffer states nothing and stays checked";
    // The last plane, row 2, column 4: (3 * 3 + 2) * 5 + 4.
    EXPECT_EQ(run("testedAt", uint32_t(2), uint32_t(4)), 59);
    EXPECT_EQ(run("testedAt", uint32_t(0), uint32_t(0)), 45);
}

// 5.1: parts under their sizes by loops' bounds.
TEST_F(XpuKernelExtentProof, aRowMajorIndexInLoopsNeedsNoCheck) {
    EXPECT_EQ(checksOn("looped", 1), 0u);
    // The last plane holds 45 to 59.
    EXPECT_EQ(run("loopedSum"), (45 + 59) * 15 / 2);
}

// 5.6: a part allowed to reach its size is not shown, and the index at the extent is refused.
TEST_F(XpuKernelExtentProof, aPartThatMayReachItsSizeStaysChecked) {
    EXPECT_GT(checksOn("loose", 1), 0u);
    EXPECT_EQ(run("looseAt", uint32_t(2), uint32_t(4)), 59);
    EXPECT_EQ(run("looseAt", uint32_t(3), uint32_t(0)), kRefused);
}

// 5.1: a signed part needs both its tests.
TEST_F(XpuKernelExtentProof, aSignedPartNeedsItsTestAgainstZero) {
    EXPECT_EQ(checksOn("signedBoth", 1), 0u);
    EXPECT_EQ(run("signedBothAt", int32_t(2), int32_t(4)), 59);
    EXPECT_GT(checksOn("signedAbove", 1), 0u);
    EXPECT_EQ(run("signedAboveAt", int32_t(2), int32_t(4)), 59);
    EXPECT_EQ(run("signedAboveAt", int32_t(-1), int32_t(0)), kRefused);
    EXPECT_EQ(checksOn("inPlace", 1), 0u);
    EXPECT_EQ(checksOn("quotient", 1), 0u);
    // An index that is itself a signed 32-bit number can read as below zero past 2^31 elements: not shown.
    EXPECT_GT(checksOn("signedIndex", 1), 0u);
}

// 5.5, 5.4.
TEST_F(XpuKernelExtentProof, theFactorsMayBeInAnyOrderAndAComputedSizeIsShownOnlyAtMostTheParameter) {
    EXPECT_EQ(checksOn("reordered", 1), 0u);
    EXPECT_EQ(checksOn("computed", 1), 0u) << "twice the width halved is at most the width";
    EXPECT_GT(checksOn("computedOver", 1), 0u) << "twice the width and two, halved, is one past it";
}

// 4.1, 4.2: a buffer is shown as a whole or not at all.
TEST_F(XpuKernelExtentProof, aBufferWithOneAccessNotShownKeepsEveryCheck) {
    EXPECT_GE(checksOn("mixed", 1), 2u);
    EXPECT_EQ(run("mixedAt", uint32_t(0)), (3 * 3 + 1) * 5 + 2);
    EXPECT_EQ(run("mixedAt", uint32_t(60)), kRefused);
}

// 2.1 on a kernel generic in its element: the launch infers the element past a parameter's annotation.
TEST_F(XpuKernelExtentProof, aGenericKernelStatesExtentsToo) {
    EXPECT_EQ(run("genericLast"), 3);
}

// 4.1 for a kernel with a barrier: element 3 takes its neighbour's 4, and element 15 wraps to 0.
TEST_F(XpuKernelExtentProof, aKernelWithABarrierIsShownAsWritten) {
    EXPECT_EQ(checksOn("staged", 1), 0u);
    EXPECT_EQ(run("stagedLast"), 400);
}

// 2.8: the documentation's example compiles, is shown whole, and sums its rows.
TEST_F(XpuKernelExtentProof, theDocumentedExampleIsShown) {
    EXPECT_EQ(checksOn("rowSums", 0) + checksOn("rowSums", 1), 0u);
    EXPECT_EQ(run("rowSumsLast"), 15 + 16 + 17 + 18 + 19);
}

// The library's forms past the spec's three, each with its twin that must stay checked.
TEST_F(XpuKernelExtentProof, theSmallerOfTwoAGatedPlaceAndAWideLoadAreShown) {
    EXPECT_EQ(checksOn("chunked", 1), 0u);
    EXPECT_EQ(run("chunkedLast"), 15 + 16 + 17 + 18 + 19);
    EXPECT_GT(checksOn("chunkedOver", 1), 0u) << "a run one longer than what is left";
    EXPECT_EQ(checksOn("gated", 1), 0u);
    EXPECT_EQ(run("gatedLast"), 3);
    EXPECT_GT(checksOn("gatedOpen", 1), 0u) << "the place is read where it may be the extent";
    EXPECT_EQ(checksOn("quads", 1), 0u);
    EXPECT_EQ(run("quadsLast"), 12 + 13 + 14 + 15);
    EXPECT_GT(checksOn("quadsShort", 1), 0u) << "one element short of the last four";
}

// 8.5, 8.6: the workgroup's number under the stated grid, a thread's under the declared block.
TEST_F(XpuKernelExtentProof, aTileIsShownByItsGridAndItsBlock) {
    EXPECT_EQ(checksOn("tiled", 0), 0u);
    EXPECT_EQ(run("tiledEnds"), 41);
    EXPECT_GT(checksOn("tiledOver", 0), 0u) << "its grid reaches one tile past the rows";
    EXPECT_EQ(run("tiledOverEnds"), kRefusedOfArgument0);
    EXPECT_EQ(checksOn("tiledByThread", 0), 0u);
    EXPECT_EQ(checksOn("laned", 0), 0u);
    EXPECT_EQ(run("lanedLast"), 3201);
    EXPECT_GT(checksOn("lanedWide", 0), 0u) << "a block of 64 reaches two rows past";
    EXPECT_GT(checksOn("tiledAnyGrid", 0), 0u) << "no grid stated";
    EXPECT_GT(checksOn("tiledAnyBlock", 0), 0u) << "no block declared";
}

// 8.5 with ragged tiles in planes: the plane under the grid's slices, a whole tile under `m0 + 4 <= m`.
TEST_F(XpuKernelExtentProof, aRaggedTileInPlanesIsShown) {
    EXPECT_EQ(checksOn("planed", 0), 0u);
    EXPECT_EQ(run("planedEnds"), 1 + 10 * 6 + 100 * 12);
    EXPECT_GT(checksOn("planedOpen", 0), 0u) << "its whole tile is not tested against the columns";
}

// A test of a place plus a number bounds the place only where the sum cannot wrap.
TEST_F(XpuKernelExtentProof, aPlacePlusANumberTestedBoundsThePlaceWhereItCannotWrap) {
    EXPECT_EQ(checksOn("eighth", 1), 0u);
    EXPECT_EQ(run("eighthAt", uint32_t(32)), 4 + 7);
    EXPECT_EQ(run("eighthAt", uint32_t(40)), 0) << "five and four is past eight: the kernel's own test keeps it out";
    EXPECT_GT(checksOn("handed", 1), 0u) << "the place may be so large that four more wraps";
    EXPECT_EQ(run("handedAt", uint32_t(4)), 4 + 7);
    EXPECT_EQ(run("handedAt", uint32_t(4294967294u)), kRefused);
}

// 5.2: the parts of an item's counter, by `/` and `%`, under the factors of what the counter was tested under.
TEST_F(XpuKernelExtentProof, thePartsOfACounterNeedNoCheck) {
    EXPECT_EQ(checksOn("pooled", 1), 0u);
    EXPECT_EQ(run("pooledWith", int32_t(0)), 23);
    // The last item is plane 1, row 2, column 3; a padding of one reads row 1, column 2: (1 * 3 + 1) * 4 + 2.
    EXPECT_EQ(run("pooledWith", int32_t(1)), 18);
    EXPECT_GT(checksOn("pooledUntested", 1), 0u) << "nothing puts the counter under the product";
    EXPECT_EQ(checksOn("halved", 1), 0u);
    EXPECT_GT(checksOn("halvedOver", 1), 0u) << "half the width rounded up past it";
    EXPECT_GT(checksOn("wrapped", 1), 0u) << "a remainder by a size that may be zero";
    EXPECT_GT(checksOn("pooledByAnother", 1), 0u) << "divided by a value that is not the product's factor";
}

// 5.3, 3.6: a strided index under the exact extent, the last element touched plus one.
TEST_F(XpuKernelExtentProof, aStridedIndexNeedsNoCheck) {
    EXPECT_EQ(checksOn("strided", 1), 0u);
    EXPECT_EQ(run("stridedSum", int64_t(15), uint32_t(5)), 2 + 5 + 8 + 11 + 14);
    EXPECT_EQ(run("stridedSum", int64_t(14), uint32_t(5)), kRefused) << "one element short of the extent";
    EXPECT_GT(checksOn("stridedLoose", 1), 0u);
    EXPECT_EQ(run("stridedLooseSum"), kRefused);
    EXPECT_EQ(run("stridedOfNone"), 0);
}

namespace {

// The hip build of the kernels above with the device checks asked for, and its device code as built.
struct OnHip {
    std::unique_ptr<CajetaJit> jit;
    std::string code;
};

// `program`'s class `cls` built for hip with the device checks, with its device code.
OnHip builtOnHip(const char* program, const char* cls, const char* tag) {
    OnHip made;
    const std::filesystem::path dir = std::filesystem::temp_directory_path()
        / ("cajeta_extent_hip_" + std::string(tag) + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    setenv("CAJETA_XPU_GPU_CHECKS", "1", 1);
    setenv("CAJETA_XPU_DUMP_BC", dir.string().c_str(), 1);
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Amdgpu};
    made.jit = CajetaJit::compile(program, cls, o);
    unsetenv("CAJETA_XPU_DUMP_BC");
    unsetenv("CAJETA_XPU_GPU_CHECKS");
    for (auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().string().find(".post.ll") == std::string::npos) continue;
        std::ifstream in(entry.path());
        std::stringstream all;
        all << in.rdbuf();
        made.code += all.str();
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return made;
}

OnHip& onHip() {
    static OnHip made;
    if (!made.jit) made = builtOnHip(kRows, "test.M", "rows_");
    return made;
}

// How many checks `code`'s device kernel `kernel` was left with on `what`, an argument's number or `own` for
// the kernel's own arrays, as its build recorded them; -1 when the kernel is not in the code.
int checksIn(const std::string& code, const std::string& kernel, const std::string& what) {
    for (size_t at = code.find("\ndefine "); at != std::string::npos; at = code.find("\ndefine ", at + 1)) {
        const size_t line = code.find('\n', at + 1);
        const size_t named = code.find(kernel, at);
        if (named == std::string::npos || named > line) continue;
        const char after = code[named + kernel.size()];
        if (after != '(' && after != '"') continue;
        if (std::isalnum(static_cast<unsigned char>(code[named - 1]))) continue;
        const size_t group = code.rfind(" #", line);
        if (group == std::string::npos || group < at) return -1;
        const std::string number = code.substr(group + 2, code.find(' ', group + 2) - group - 2);
        // Each module's groups follow its functions, so the first one after this function is its own.
        const size_t attrs = code.find("\nattributes #" + number + " = {", line);
        if (attrs == std::string::npos) return -1;
        const std::string all = code.substr(attrs, code.find('\n', attrs + 1) - attrs);
        const std::string key = "\"cajeta.xpu.checks." + what + "\"=\"";
        const size_t found = all.find(key);
        return found == std::string::npos ? 0 : std::stoi(all.substr(found + key.size()));
    }
    return -1;
}

int checksOnDevice(const std::string& kernel, unsigned argument) {
    return checksIn(onHip().code, kernel, std::to_string(argument));
}

// A matrix's rows scaled from a shared array: each lane reads the rows it holds, two apart from its half of
// the wave. With sixteen factors every read is inside; with fifteen the last row's is one past.
const char* kRowsOfAMatrix = R"CJ(package test;
import cajeta.xpu.Barrier;
import cajeta.xpu.CooperativeMatrix;
import cajeta.xpu.Kernel;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Shared;
public class R {
    @Kernel(targets = {"gpu"})
    public static void scaled(KernelBuffer<float32> y) {
        Shared<float32> rowF = shared float32[16];
        Shared<float32> colF = shared float32[16];
        uint32 t = KernelThread.x();
        rowF[t % 16] = 1.0f;
        colF[t % 16] = 2.0f;
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> acc;
        acc.splat(0.0f);
        acc.rank1Accum(rowF, colF);
        acc.store(y, 0, 0, 16);
    }
    @Kernel(targets = {"gpu"})
    public static void scaledShort(KernelBuffer<float32> y) {
        Shared<float32> rowF = shared float32[15];
        Shared<float32> colF = shared float32[16];
        uint32 t = KernelThread.x();
        rowF[t % 15] = 1.0f;
        colF[t % 16] = 2.0f;
        Barrier.workgroup();
        CooperativeMatrix<float32,16,16,2> acc;
        acc.splat(0.0f);
        acc.rank1Accum(rowF, colF);
        acc.store(y, 0, 0, 16);
    }
    public static int32 run() { return 1; }
}
)CJ";

template <typename... A> int32_t onDevice(const char* name, A... a) {
    return onHip().jit->lookup<int32_t (*)(A...)>(name)(a...);
}

// What a device's refusal reads as through the launchers above: it names the kernel and no argument.
const int32_t kRefusedAtSync = -9;

} // namespace

// 4.1 on the device: the three forms, shown, with no check on the stated buffer in the device code.
TEST(XpuKernelExtentProofOnHip, theThreeFormsNeedNoCheckOnTheDevice) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    for (const char* kernel : {"tested", "looped", "signedBoth", "reordered", "pooled", "strided"}) {
        EXPECT_EQ(checksOnDevice(kernel, 1), 0) << kernel;
        EXPECT_GT(checksOnDevice(kernel, 0), 0) << kernel << ": the output buffer states nothing and stays checked";
    }
    EXPECT_EQ(onDevice("testedAt", uint32_t(2), uint32_t(4)), 59);
    EXPECT_EQ(onDevice("loopedSum"), (45 + 59) * 15 / 2);
    EXPECT_EQ(onDevice("signedBothAt", int32_t(2), int32_t(4)), 59);
    EXPECT_EQ(onDevice("pooledWith", int32_t(1)), 18);
    EXPECT_EQ(onDevice("stridedSum", int64_t(15), uint32_t(5)), 2 + 5 + 8 + 11 + 14);
}

// 8.5 to 8.7 on the device.
TEST(XpuKernelExtentProofOnHip, aTileIsShownByItsGridAndItsBlockOnTheDevice) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    EXPECT_EQ(checksOnDevice("tiled", 0), 0);
    EXPECT_EQ(onDevice("tiledEnds"), 41);
    EXPECT_EQ(checksOnDevice("tiledByThread", 0), 0);
    EXPECT_EQ(checksOnDevice("laned", 0), 0);
    EXPECT_EQ(onDevice("lanedLast"), 3201);
    EXPECT_GT(checksOnDevice("lanedWide", 0), 0);
    EXPECT_GT(checksOnDevice("tiledOver", 0), 0);
    EXPECT_GT(checksOnDevice("tiledAnyGrid", 0), 0);
    EXPECT_GT(checksOnDevice("tiledAnyBlock", 0), 0);
    EXPECT_EQ(onDevice("tiledOverEnds"), kRefusedAtSync);
}

// A test of a sum bounds the same terms of a place worked out at the sum's width, where both wrap together.
TEST_F(XpuKernelExtentProof, aSumTestedBoundsItsTermsInAPlaceOfTheSameWidth) {
    EXPECT_EQ(checksOn("summed", 0), 0u);
    EXPECT_EQ(run("summedAt", 0, uint32_t(1), uint32_t(2)), 9 + 100 * 7);
    EXPECT_EQ(run("summedAt", 0, uint32_t(2), uint32_t(2)), 9 + 100 * 11) << "column four of four: the kernel's own test keeps it out";
    EXPECT_EQ(run("summedAt", 0, uint32_t(4294967295u), uint32_t(2)), 7 + 100 * 11) << "the sum and the place both wrap to column one";
    EXPECT_EQ(checksOn("summedTimes", 0), 0u);
    // Column three of row two, column-major: element 3 * 3 + 2 is 11.
    EXPECT_EQ(run("summedAt", 2, uint32_t(1), uint32_t(2)), 9 + 100 * 7);
    EXPECT_GT(checksOn("summedWide", 0), 0u) << "widened first, the place does not wrap with the test";
    EXPECT_EQ(run("summedAt", 1, uint32_t(1), uint32_t(2)), 9 + 100 * 7);
    EXPECT_EQ(run("summedAt", 1, uint32_t(4294967295u), uint32_t(2)), kRefusedOfArgument0);
}

// An access a kernel cannot reach is not held against its buffer.
TEST_F(XpuKernelExtentProof, anAccessBehindATestThatIsNeverTrueIsNotCounted) {
    EXPECT_EQ(checksOn("never", 0), 0u);
    EXPECT_EQ(run("neverAt", 0, uint32_t(3)), 5);
    EXPECT_EQ(checksOn("neverBoth", 0), 0u);
    EXPECT_EQ(run("neverAt", 3, uint32_t(3)), 5);
    EXPECT_GT(checksOn("sometimes", 0), 0u) << "its test is handed in";
    EXPECT_EQ(run("neverAt", 1, uint32_t(3)), 5);
    EXPECT_EQ(run("neverAt", 2, uint32_t(3)), kRefusedOfArgument0);
}


// A place rounded down to a vector's width, as a stated alignment rounds it, is under what the place is under.
TEST_F(XpuKernelExtentProof, aPlaceWithBitsClearedIsAtMostThePlace) {
    EXPECT_EQ(checksOn("rounded", 0), 0u);
    EXPECT_EQ(run("neverAt", 4, uint32_t(4)), 3) << "five of six, rounded down to four";
    EXPECT_GT(checksOn("roundedUp", 0), 0u) << "bits set may pass the end";
    EXPECT_EQ(run("neverAt", 5, uint32_t(4)), kRefusedOfArgument0) << "four with its low bits set is seven, past six";
}

// A value that is one thing or another by a test is under what each of them is under.
TEST_F(XpuKernelExtentProof, aJoinIsUnderWhatEveryWayInIsUnder) {
    EXPECT_EQ(checksOn("turned", 0), 0u);
    EXPECT_EQ(run("turnedAt", 0, uint32_t(5), uint32_t(6)), 3) << "five and six taken back by eight";
    EXPECT_EQ(run("turnedAt", 0, uint32_t(1), uint32_t(14)), 7);
    EXPECT_EQ(run("turnedAt", 0, uint32_t(9), uint32_t(1)), -1) << "place nine of eight: the kernel's own test keeps it out";
    EXPECT_GT(checksOn("turnedOpen", 0), 0u) << "a turn of any size is past the count after one taking back";
    EXPECT_EQ(run("turnedAt", 1, uint32_t(5), uint32_t(6)), 3);
    EXPECT_EQ(run("turnedAt", 1, uint32_t(5), uint32_t(20)), kRefusedOfArgument0) << "five and twenty less eight is seventeen";
}

// A count of slabs between two places that is above zero puts the first place a slab under the second.
TEST_F(XpuKernelExtentProof, aCountOfSlabsAboveZeroBoundsThePlaceCountedFrom) {
    EXPECT_EQ(checksOn("slabbed", 1), 0u);
    EXPECT_EQ(run("slabbedAt", 0, uint32_t(2), uint32_t(11)), 7 + 7 + 15) << "two slabs from two: the ends of the first, then of each";
    EXPECT_EQ(run("slabbedAt", 0, uint32_t(9), uint32_t(12)), 0) << "three left is no slab";
    EXPECT_EQ(run("slabbedAt", 0, uint32_t(11), uint32_t(4)), 0) << "out of order: the kernel's own test keeps it out";
    EXPECT_GT(checksOn("slabbedOpen", 1), 0u) << "out of order the difference wraps to a large count";
    EXPECT_EQ(run("slabbedAt", 1, uint32_t(2), uint32_t(11)), 7);
    EXPECT_EQ(run("slabbedAt", 1, uint32_t(11), uint32_t(4)), kRefused) << "eleven to fourteen is past twelve";
}

// Two bounds that each lead to the other are followed only so far: the search ends, shown or not.
TEST_F(XpuKernelExtentProof, aSearchThatGoesRoundEnds) {
    EXPECT_EQ(checksOn("cutOff", 1), 0u);
    EXPECT_EQ(run("slabbedAt", 2, uint32_t(8), uint32_t(100)), 8 + 11) << "a chunk of a hundred cut off at twelve";
    EXPECT_EQ(run("slabbedAt", 2, uint32_t(10), uint32_t(100)), 0) << "two left is no slab";
    EXPECT_GT(checksOn("cutOffOver", 1), 0u) << "one further on may pass the end";
    EXPECT_EQ(run("slabbedAt", 3, uint32_t(4), uint32_t(100)), 5 + 8);
    EXPECT_EQ(run("slabbedAt", 3, uint32_t(8), uint32_t(100)), kRefused) << "nine to twelve is past twelve";
}

// A join of two ways tested strictly unlike what one hands it was reached the other way, and what that way
// tested holds at the access.
TEST_F(XpuKernelExtentProof, aJoinTestedUnlikeOneWayWasReachedTheOther) {
    EXPECT_EQ(checksOn("cameWide", 1), 0u);
    EXPECT_EQ(run("cameAt", 0, uint32_t(5)), 5);
    EXPECT_EQ(run("cameAt", 0, uint32_t(13)), 0) << "thirteen of twelve is not the wide way: nothing is read";
    EXPECT_GT(checksOn("cameEither", 1), 0u) << "at or past the start is either way";
    EXPECT_EQ(run("cameAt", 1, uint32_t(5)), 5);
    EXPECT_EQ(run("cameAt", 1, uint32_t(13)), kRefused);
}

// A 64-bit place that starts from a widened 32-bit number and goes on only where its step added is, signed,
// at or under a widened end is never negative, so the test bounds it as an unsigned one does.
TEST_F(XpuKernelExtentProof, aWidenedPlaceTestedSignedIsBoundedByItsEnd) {
    EXPECT_EQ(checksOn("wideStep", 1), 0u);
    EXPECT_EQ(run("wideStepAt", 0, uint32_t(2), uint32_t(100)), 7 + 15 + 10) << "two steps of four from two, then the one left";
    EXPECT_EQ(run("wideStepAt", 0, uint32_t(13), uint32_t(100)), 0) << "a start past the end reads nothing";
    EXPECT_GT(checksOn("wideStepOver", 1), 0u) << "the element after a tested step may be the end";
    EXPECT_EQ(run("wideStepAt", 1, uint32_t(2), uint32_t(100)), 6 + 10);
    EXPECT_EQ(run("wideStepAt", 1, uint32_t(4), uint32_t(100)), kRefused) << "eight to twelve reads element twelve";
}

// A signed division of values that are never negative divides as an unsigned one: a 64-bit place divided into
// blocks is under the count of blocks, and an element within a block under the block's size.
TEST_F(XpuKernelExtentProof, aSignedDivisionOfWhatIsNeverNegativeFindsTheBlock) {
    EXPECT_EQ(checksOn("blocked", 1), 0u);
    EXPECT_EQ(run("blockedAt", 0, uint32_t(0), uint32_t(20)), 4 + 5) << "value twenty is the second block's fifth: its first element and its second";
    EXPECT_EQ(run("blockedAt", 0, uint32_t(0), uint32_t(47)), 8 + 11) << "the last value reads the last element";
    EXPECT_EQ(run("blockedAt", 0, uint32_t(1), uint32_t(0)), 0) << "a row past the rows reads nothing";
    EXPECT_GT(checksOn("blockedOver", 1), 0u) << "an element counted in twos may pass the block";
    EXPECT_EQ(run("blockedAt", 1, uint32_t(0), uint32_t(20)), 4 + 6);
    EXPECT_EQ(run("blockedAt", 1, uint32_t(0), uint32_t(47)), kRefused) << "the last block's eighth element is past twelve";
}

// A place tested through its step added, under an end that is at most whole blocks of values, divides into a
// block under the count of blocks: the row's first block and that one stay in the row.
TEST_F(XpuKernelExtentProof, aSteppedPlaceDividedIntoBlocksStaysInItsRow) {
    EXPECT_EQ(checksOn("blockRow", 1), 0u);
    EXPECT_EQ(run("blockRowAt", 0, uint32_t(0), uint32_t(0), uint32_t(100)), 6 + 38 + 70) << "every fourth value of three blocks";
    EXPECT_EQ(run("blockRowAt", 0, uint32_t(0), uint32_t(16), uint32_t(8)), 8 + 9) << "two values of the second block";
    EXPECT_EQ(run("blockRowAt", 0, uint32_t(1), uint32_t(0), uint32_t(100)), 0) << "a row past the rows reads nothing";
    EXPECT_GT(checksOn("blockRowOver", 1), 0u) << "a block rounded up may be the one after the last";
    EXPECT_EQ(run("blockRowAt", 1, uint32_t(0), uint32_t(0), uint32_t(8)), 0 + 9);
    EXPECT_EQ(run("blockRowAt", 1, uint32_t(0), uint32_t(40), uint32_t(8)), kRefused) << "value forty rounds up to a fourth block";
}

// A stated count the kernel tests above a number is at least the next: columns read under `n > 0`, `n > 1`
// and `n > 2` are inside `(n - 1) * stride + rows`.
TEST_F(XpuKernelExtentProof, aStatedCountTestedAboveANumberIsAtLeastTheNext) {
    EXPECT_EQ(checksOn("columns", 1), 0u);
    EXPECT_EQ(run("columnsAt", 0, uint32_t(3), uint32_t(1)), 1 + 5 + 9);
    EXPECT_EQ(run("columnsAt", 0, uint32_t(1), uint32_t(1)), 1);
    EXPECT_EQ(run("columnsAt", 0, uint32_t(0), uint32_t(1)), 0) << "no columns: nothing is read";
    EXPECT_GT(checksOn("columnsOver", 1), 0u) << "the third column under a test of two";
    EXPECT_EQ(run("columnsAt", 1, uint32_t(3), uint32_t(1)), 1 + 5 + 9);
    EXPECT_EQ(run("columnsAt", 1, uint32_t(2), uint32_t(1)), kRefused) << "the third column of two is past eight";
}

// 5.9: an offset held to the last column's by a test is inside the columns stated; held to one past, it is not.
TEST_F(XpuKernelExtentProof, anOffsetHeldToTheLastColumnsByATestIsInside) {
    EXPECT_EQ(checksOn("pairs", 1), 0u);
    EXPECT_EQ(run("columnsAt", 2, uint32_t(2), uint32_t(1)), 1 + 5);
    EXPECT_EQ(run("columnsAt", 2, uint32_t(1), uint32_t(1)), 1 + 1) << "one column: the second read is the first again";
    EXPECT_EQ(run("columnsAt", 2, uint32_t(0), uint32_t(1)), 0);
    EXPECT_GT(checksOn("pairsOver", 1), 0u);
    EXPECT_EQ(run("columnsAt", 3, uint32_t(2), uint32_t(1)), 1 + 5);
    EXPECT_EQ(run("columnsAt", 3, uint32_t(1), uint32_t(1)), kRefused) << "the second column of one is past four";
    EXPECT_GT(checksOn("pairsUntested", 1), 0u) << "one less than a count not tested above zero may wrap";
    EXPECT_EQ(run("columnsAt", 4, uint32_t(2), uint32_t(1)), 1 + 5);
    EXPECT_EQ(run("columnsAt", 4, uint32_t(0), uint32_t(1)), kRefused) << "no columns state nothing";
}

// A counter that steps by fours from a place, tested under an end that is whole fours from the same place, is
// four under it; an end the kernel tests past its start is the rounded one.
TEST_F(XpuKernelExtentProof, aStepTestedUnderAnEndInTheSameStepsIsAWholeStepUnderIt) {
    EXPECT_EQ(checksOn("stepped", 1), 0u);
    EXPECT_EQ(run("steppedAt", 0, uint32_t(2), uint32_t(100), uint32_t(0)), 7 + 15) << "two fours from two: ten is the rounded end";
    EXPECT_EQ(run("steppedAt", 0, uint32_t(0), uint32_t(7), uint32_t(0)), 3) << "one four of seven";
    EXPECT_EQ(run("steppedAt", 0, uint32_t(10), uint32_t(100), uint32_t(0)), 0) << "two left is no four";
    EXPECT_GT(checksOn("steppedOdd", 1), 0u) << "an end in twos leaves a step of four two short";
    EXPECT_EQ(run("steppedAt", 1, uint32_t(0), uint32_t(8), uint32_t(0)), 4 + 7);
    EXPECT_EQ(run("steppedAt", 1, uint32_t(2), uint32_t(100), uint32_t(0)), kRefused) << "ten to thirteen is past twelve";
}

// The walk turned by whole fours under the count, each step taken back past the rounded end, stays under it.
TEST_F(XpuKernelExtentProof, aTurnedStepStaysUnderTheRoundedEnd) {
    EXPECT_EQ(checksOn("rolled", 1), 0u);
    EXPECT_EQ(run("steppedAt", 2, uint32_t(0), uint32_t(100), uint32_t(4)), 11 + 19 + 3) << "from four, then eight, then back to nought";
    EXPECT_EQ(run("steppedAt", 2, uint32_t(0), uint32_t(8), uint32_t(1)), 3 + 11) << "a chunk under the count is not turned";
    EXPECT_GT(checksOn("rolledOver", 1), 0u) << "a turn of the whole count starts at the end";
    EXPECT_EQ(run("steppedAt", 3, uint32_t(0), uint32_t(100), uint32_t(1)), 4 + 7);
    EXPECT_EQ(run("steppedAt", 3, uint32_t(0), uint32_t(100), uint32_t(3)), kRefused) << "twelve to fifteen is past twelve";
}

// The ragged tile in planes and the tested place plus a number, on the device.
TEST(XpuKernelExtentProofOnHip, aRaggedTileInPlanesIsShownOnTheDevice) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    EXPECT_EQ(checksOnDevice("planed", 0), 0);
    EXPECT_EQ(onDevice("planedEnds"), 1 + 10 * 6 + 100 * 12);
    EXPECT_GT(checksOnDevice("planedOpen", 0), 0);
    EXPECT_EQ(checksOnDevice("eighth", 1), 0);
    EXPECT_EQ(onDevice("eighthAt", uint32_t(32)), 4 + 7);
    EXPECT_GT(checksOnDevice("handed", 1), 0);
    EXPECT_EQ(onDevice("handedAt", uint32_t(4)), 4 + 7);
    EXPECT_EQ(checksOnDevice("summed", 0), 0);
    EXPECT_EQ(onDevice("summedAt", 0, uint32_t(1), uint32_t(2)), 9 + 100 * 7);
    EXPECT_EQ(checksOnDevice("summedTimes", 0), 0);
    EXPECT_GT(checksOnDevice("summedWide", 0), 0);
    EXPECT_EQ(checksOnDevice("never", 0), 0);
    EXPECT_EQ(onDevice("neverAt", 0, uint32_t(3)), 5);
    EXPECT_EQ(checksOnDevice("neverBoth", 0), 0);
    EXPECT_GT(checksOnDevice("sometimes", 0), 0);
    EXPECT_EQ(checksOnDevice("turned", 0), 0);
    EXPECT_EQ(onDevice("turnedAt", 0, uint32_t(5), uint32_t(6)), 3);
    EXPECT_GT(checksOnDevice("turnedOpen", 0), 0);
    EXPECT_EQ(checksOnDevice("slabbed", 1), 0);
    EXPECT_EQ(onDevice("slabbedAt", 0, uint32_t(2), uint32_t(11)), 7 + 7 + 15);
    EXPECT_GT(checksOnDevice("slabbedOpen", 1), 0);
    EXPECT_EQ(checksOnDevice("stepped", 1), 0);
    EXPECT_EQ(onDevice("steppedAt", 0, uint32_t(2), uint32_t(100), uint32_t(0)), 7 + 15);
    EXPECT_GT(checksOnDevice("steppedOdd", 1), 0);
    EXPECT_EQ(checksOnDevice("rolled", 1), 0);
    EXPECT_EQ(onDevice("steppedAt", 2, uint32_t(0), uint32_t(100), uint32_t(4)), 11 + 19 + 3);
    EXPECT_GT(checksOnDevice("rolledOver", 1), 0);
    EXPECT_EQ(checksOnDevice("cameWide", 1), 0);
    EXPECT_EQ(onDevice("cameAt", 0, uint32_t(5)), 5);
    EXPECT_GT(checksOnDevice("cameEither", 1), 0);
}

// A lane's rows of a matrix come from its place in its wave, which is under the wave's width: a shared array
// that holds every row is read with no check, and one a row short keeps its check.
TEST(XpuKernelExtentProofOnHip, aMatrixsRowsOfASharedArrayNeedNoCheck) {
    CAJETA_SKIP_IF_NO_HIP();
    OnHip made = builtOnHip(kRowsOfAMatrix, "test.R", "matrix_");
    ASSERT_NE(made.jit, nullptr);
    EXPECT_EQ(checksIn(made.code, "scaled", "own"), 0);
    EXPECT_GT(checksIn(made.code, "scaledShort", "own"), 0);
    // Without the wave's width the same read is one past as far as the build can tell.
    setenv("CAJETA_XPU_FAULT", "bounds-lanes-loose", 1);
    OnHip loose = builtOnHip(kRowsOfAMatrix, "test.R", "matrix_loose_");
    unsetenv("CAJETA_XPU_FAULT");
    ASSERT_NE(loose.jit, nullptr);
    EXPECT_GT(checksIn(loose.code, "scaled", "own"), 0);
}

// A stated count tested above a number, and an offset held to the last column's, on the device; their twins
// stay checked and are refused inside the twelve the test owns.
TEST(XpuKernelExtentProofOnHip, aCountTestedAndAnOffsetHeldNeedNoCheckOnTheDevice) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    EXPECT_EQ(checksOnDevice("columns", 1), 0);
    EXPECT_EQ(checksOnDevice("pairs", 1), 0);
    EXPECT_EQ(onDevice("columnsAt", 0, uint32_t(3), uint32_t(1)), 1 + 5 + 9);
    EXPECT_EQ(onDevice("columnsAt", 2, uint32_t(2), uint32_t(1)), 1 + 5);
    EXPECT_EQ(onDevice("columnsAt", 2, uint32_t(1), uint32_t(1)), 1 + 1);
    for (const char* kernel : {"columnsOver", "pairsOver", "pairsUntested"}) EXPECT_GT(checksOnDevice(kernel, 1), 0) << kernel;
    EXPECT_EQ(onDevice("columnsAt", 1, uint32_t(2), uint32_t(1)), kRefusedAtSync);
    EXPECT_EQ(onDevice("columnsAt", 3, uint32_t(1), uint32_t(1)), kRefusedAtSync);
    EXPECT_EQ(onDevice("columnsAt", 4, uint32_t(0), uint32_t(1)), kRefusedAtSync);
}

// Their twins stay checked and raise at the sync. Each overrun is inside the buffer it is made on.
TEST(XpuKernelExtentProofOnHip, theTwinsStayCheckedOnTheDevice) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    for (const char* kernel : {"loose", "signedAbove", "signedIndex", "computedOver", "pooledUntested", "pooledByAnother",
                               "stridedLoose", "mixed"})
        EXPECT_GT(checksOnDevice(kernel, 1), 0) << kernel;
    EXPECT_EQ(onDevice("looseAt", uint32_t(2), uint32_t(4)), 59);
    EXPECT_EQ(onDevice("looseAt", uint32_t(3), uint32_t(0)), kRefusedAtSync);
    EXPECT_EQ(onDevice("looseAt", uint32_t(2), uint32_t(4)), 59);
    EXPECT_EQ(onDevice("stridedLooseSum"), kRefusedAtSync);
    EXPECT_EQ(onDevice("mixedAt", uint32_t(60)), kRefusedAtSync);
    EXPECT_EQ(onDevice("mixedAt", uint32_t(0)), (3 * 3 + 1) * 5 + 2);
}

// 6.3: a buffer with no extent that is checked at each access is listed in the kernel's manifest; stated and
// shown, it is not. A buffer whose extent is stated and not shown is not listed either: it has said its size.
TEST(XpuKernelExtentUnstated, theManifestListsABufferCheckedAtEachAccessWithNoExtent) {
    // On the cpu `out[t]` is not listed: its check is made once, before the loop over the block's items.
    EXPECT_EQ(unstatedOf("pooledUnstated"), "x");
    EXPECT_EQ(unstatedOf("pooled"), "");
    EXPECT_EQ(unstatedOf("pooledUntested"), "");
    // A plain map is listed whole: its vector loop checks each buffer at every step, under the kernel's test.
    EXPECT_EQ(unstatedOf("mapped"), "out,a,b");
    EXPECT_EQ(unstatedOf("mappedStated"), "");
    EXPECT_EQ(checksOn("mappedStated", 0) + checksOn("mappedStated", 1) + checksOn("mappedStated", 2), 0u);
}

// The same list from the device code, with the device checks asked for.
TEST(XpuKernelExtentUnstated, theDeviceBuildListsTheSame) {
    CAJETA_SKIP_IF_NO_HIP();
    ASSERT_NE(onHip().jit, nullptr);
    setenv("CAJETA_XPU_GPU_CHECKS", "1", 1);
    Compiler compiler;
    auto module = compileForInspection(compiler, kRows);
    std::vector<MethodPtr> kernels;
    for (auto& [k, m] : module->getStructures()["test.M"]->getMethods())
        if (m && cajeta::xpu::isKernel(*m) && (m->getName() == "pooled" || m->getName() == "pooledUnstated")) kernels.push_back(m);
    llvm::LLVMContext ctx;
    llvm::Module host("xpu_extent_unstated_device_host", ctx);
    std::vector<cajeta::xpu::KernelManifest> all;
    cajeta::xpu::amd::emitKernelRegistration(kernels, host, "gfx1151", {}, &all);
    unsetenv("CAJETA_XPU_GPU_CHECKS");
    ASSERT_EQ(all.size(), 2u);
    for (const cajeta::xpu::KernelManifest& m : all) {
        std::string listed;
        for (auto& u : m.unstated) listed += (listed.empty() ? "" : ",") + u.param;
        EXPECT_EQ(listed, m.kernel == "test.M.pooled" ? "out" : "out,x") << m.kernel;
    }
}
