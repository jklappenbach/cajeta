//
// A kernel whose @Wave(width) is a class template's non-type argument is built
// once per width, and a plan holds the members side by side and selects the one
// built for the device's wave (kernel-patterns spec 8.1, 17.5.5). On a backend
// whose wave can never be that width the member is OUT OF TARGET: no device
// code, no gate error, listed with the off-target kernels, and a launch of it
// is refused with the wave reason. A width written as a literal on the kernel
// itself keeps the gate error: there the author asked this backend for it.
// (kernel-patterns 18.1.1: kernels 0.3.0's sixteen 64-lane members failed the
// nvptx build.)
//
#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/nvidia/NvptxBackend.h"
#include "XpuDeviceTestUtil.h"

#include <cstdlib>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

namespace fs = std::filesystem;
using cajeta_test::CajetaJit;

namespace {

std::string sourceRoot() {
    const char* envRoot = std::getenv("CAJETA_SOURCE_ROOT");
    if (envRoot && *envRoot) return envRoot;
#ifdef CAJETA_SOURCE_ROOT_DEFAULT
    return CAJETA_SOURCE_ROOT_DEFAULT;
#else
    return ".";
#endif
}

// `WIDTH` is replaced by the template parameter or by a literal.
const char* kWv = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
import cajeta.xpu.Wave;
import cajeta.xpu.XpuLaunchException;
import cajeta.lang.String;
@Instantiate({Wv<32>, Wv<64>})
public final class Wv<uint32 W> {
    public Wv() { return; }

    @Kernel(targets = {"gpu"})
    @Wave(width = WIDTH)
    public static void run(KernelBuffer<uint32> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        uint32 lanes = Wave.reduceSum(1);
        if (i < n) { y[(int64) i] = lanes * 1000 + Wave.width(); }
    }

    /** y[k] when the launch ran; -1 when it was refused, -3 when the refusal
     *  also names the wave. */
    public int32 at(int32 k) {
        KernelBuffer<uint32> y = heap KernelBuffer<uint32>((uint64) 64L);
        KernelStream s #= KernelStream.current();
        int32 r = 0;
        try {
            run.launch(s, grid: [1], block: [64])(y, 64);
            s.sync();
            uint32[] got = heap uint32[64L];
            y.download(got);
            r = (int32) got[k];
        } catch (XpuLaunchException e) {
            String m = e.getMessage();
            r = -1;
            if (m.contains("@Wave(width)")) { r = -3; }
        }
        return r;
    }
}
)CJ";

const char* kM = R"CJ(
package test;
import cajeta.lang.String;
import cajeta.xpu.Device;
public class M {
    public static int32 narrow() { Wv<32> a #= heap Wv<32>(); return a.at(40); }
    public static int32 wide() { Wv<64> b #= heap Wv<64>(); return b.at(40); }
    /** Bit 1: a 64-lane member is listed off target; bit 2: no 32-lane member is. */
    public static int32 listed() {
        int32 bits = 2;
        int32 n = Device.offTargetKernelCount();
        int32 i = 0;
        while (i < n) {
            String name #= Device.offTargetKernel(i);
            if (name.contains("Wv_64")) { bits = bits | 1; }
            if (name.contains("Wv_32")) { bits = bits & 1; }
            i = i + 1;
        }
        return bits;
    }
    public static void main(String[] args) { }
}
)CJ";

std::string wv(const std::string& width) {
    std::string s = kWv;
    const std::string from = "WIDTH";
    s.replace(s.find(from), from.size(), width);
    return s;
}

struct Built {
    int rc = -1;
    std::string log;
};

// The compiler binary's own verdict, gate enforcing: the JIT harness sweeps.
Built build(const std::string& wvSource) {
    Built b;
    std::string bin = sourceRoot() + "/build/src/cajeta";
    static std::mt19937_64 rng(std::random_device{}());
    fs::path root = fs::temp_directory_path()
                  / ("cajeta_xpu_wave_oot_" + std::to_string(rng()));
    fs::create_directories(root / "src" / "test");
    fs::create_directories(root / "out");
    std::ofstream(root / "src" / "test" / "Wv.cajeta") << wvSource;
    std::ofstream(root / "src" / "test" / "M.cajeta") << kM;
    std::string cmd = "\"" + bin + "\" --emit=obj --xpu-backend=nvptx test.M.main \""
        + (root / "src").string() + "\" \"" + (root / "out").string() + "\" > \""
        + (root / "build.log").string() + "\" 2>&1";
    int raw = std::system(cmd.c_str());
#if defined(_WIN32)
    b.rc = raw;
#else
    b.rc = WIFEXITED(raw) ? WEXITSTATUS(raw) : raw;
#endif
    std::ifstream in(root / "build.log");
    b.log.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    std::error_code ec;
    fs::remove_all(root, ec);
    return b;
}

bool canBuild() {
    return fs::exists(sourceRoot() + "/build/src/cajeta")
        && !cajeta::xpu::nvidia::findPtxas().empty();
}

std::unique_ptr<CajetaJit> onNvptx() {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Nvptx};
    // One source for the JIT: M without its own package and import lines (Wv's
    // header already imports String; Device is added to it).
    std::string m = kM;
    m = m.substr(m.find("public class M"));
    std::string w = wv("W");
    const std::string imp = "import cajeta.lang.String;\n";
    w.insert(w.find(imp), "import cajeta.xpu.Device;\n");
    return CajetaJit::compile((w + m).c_str(), "test.M", o);
}

// The same family on amdgpu, whose wave is 32 or 64 lanes: a 16-lane member beside the 64-lane one.
const char* kAmdM = R"CJ(
public class M {
    public static int32 narrow() { Wv<16> a #= heap Wv<16>(); return a.at(40); }
    public static int32 wide() { Wv<64> b #= heap Wv<64>(); return b.at(40); }
    /** Bit 1: the 16-lane member is listed off target; bit 2: the 64-lane one is not. */
    public static int32 listed() {
        int32 bits = 2;
        int32 n = Device.offTargetKernelCount();
        int32 i = 0;
        while (i < n) {
            String name #= Device.offTargetKernel(i);
            if (name.contains("Wv_16")) { bits = bits | 1; }
            if (name.contains("Wv_64")) { bits = bits & 1; }
            i = i + 1;
        }
        return bits;
    }
    public static void main(String[] args) { }
}
)CJ";

std::unique_ptr<CajetaJit> onAmdgpu() {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Amdgpu};
    std::string w = wv("W");
    const std::string both = "@Instantiate({Wv<32>, Wv<64>})";
    w.replace(w.find(both), both.size(), "@Instantiate({Wv<16>, Wv<64>})");
    const std::string imp = "import cajeta.lang.String;\n";
    w.insert(w.find(imp), "import cajeta.xpu.Device;\n");
    return CajetaJit::compile((w + kAmdM).c_str(), "test.M", o);
}

}  // namespace

// The amdgpu arm: a 16-lane member is off target there, its launch is refused with the wave
// reason, and the 64-lane sibling runs a full wave.
TEST(XpuWaveOutOfTarget, aMemberAmdgpuCannotRunIsOffTargetAndItsSiblingRuns) {
    CAJETA_SKIP_IF_NO_HIP();
    auto jit = onAmdgpu();
    ASSERT_NE(jit, nullptr);
    auto listed = jit->lookup<int32_t (*)()>("listed");
    auto narrow = jit->lookup<int32_t (*)()>("narrow");
    auto wide = jit->lookup<int32_t (*)()>("wide");
    ASSERT_TRUE(listed && narrow && wide);
    EXPECT_EQ(listed(), 1 | 2);
    EXPECT_EQ(narrow(), -3);
    EXPECT_EQ(wide(), 64 * 1000 + 64);
}

// DOES NOT FIRE: the 64-lane member of a width template is not a gate error on nvptx.
TEST(XpuWaveOutOfTarget, aTemplateWidthNvptxCannotRunIsNotAGateError) {
    if (!canBuild()) GTEST_SKIP() << "compiler binary or ptxas not found";
    Built b = build(wv("W"));
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped]"), std::string::npos) << b.log;
}

// FIRES: the same width written as a literal is the author asking nvptx for it.
TEST(XpuWaveOutOfTarget, aLiteralWidthNvptxCannotRunKeepsTheGateError) {
    if (!canBuild()) GTEST_SKIP() << "compiler binary or ptxas not found";
    Built b = build(wv("64"));
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("whose wave cannot be 64 lanes"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
}

// The member is listed with the off-target kernels, and its 32-lane sibling is not.
TEST(XpuWaveOutOfTarget, theMemberIsListedOffTargetOnNvptx) {
    CAJETA_SKIP_IF_NO_CUDA();
    auto jit = onNvptx();
    ASSERT_NE(jit, nullptr);
    auto listed = jit->lookup<int32_t (*)()>("listed");
    ASSERT_NE(listed, nullptr);
    EXPECT_EQ(listed(), 1 | 2);
}

// A launch of it is refused with the wave reason and never runs; the sibling runs.
TEST(XpuWaveOutOfTarget, aLaunchOfTheMemberIsRefusedWithTheWaveReason) {
    CAJETA_SKIP_IF_NO_CUDA();
    auto jit = onNvptx();
    ASSERT_NE(jit, nullptr);
    auto narrow = jit->lookup<int32_t (*)()>("narrow");
    auto wide = jit->lookup<int32_t (*)()>("wide");
    ASSERT_TRUE(narrow && wide);
    EXPECT_EQ(narrow(), 32 * 1000 + 32);
    EXPECT_EQ(wide(), -3);
}
