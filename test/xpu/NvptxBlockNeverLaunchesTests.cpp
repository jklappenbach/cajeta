//
// A kernel whose stated block can never launch (kernel-patterns 18.2.2). ptxas
// assembles a kernel at any register count the author allows, and a launch
// then fails in the driver when one full block needs more registers than an
// SM has: CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES (701), measured on sm_89 at 1024
// threads by 116 registers and at 512 by 136. The build now says so, by name,
// before a launch can find out. A block that fits builds as before.
//
#include "gtest/gtest.h"
#include "cajeta/xpu/nvidia/NvptxBackend.h"

#include <cstdlib>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

namespace fs = std::filesystem;
using namespace cajeta::xpu::nvidia;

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

// A hundred values live across a store: ptxas gives it over a hundred registers
// when the author's bound lets it. `THREADS` is the stated maxThreads.
const char* kFat = R"CJ(
package test;
import cajeta.lang.String;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelThread;
public class M {
    @Kernel
    @Occupancy(maxThreads = THREADS, maxRegisters = 128)
    public static void fat(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i >= n) { return; }
LOADS
        y[(int64) i] = 0.0f;
        y[(int64) i] = USES;
    }
    public static void main(String[] args) { }
}
)CJ";

std::string fat(const std::string& threads) {
    std::string s = kFat;
    auto put = [&](const std::string& from, const std::string& to) {
        s.replace(s.find(from), from.size(), to);
    };
    put("THREADS", threads);
    put("LOADS", "        float32 a0 = x[(int64) (i + 0)];\n        float32 a1 = x[(int64) (i + 1)];\n        float32 a2 = x[(int64) (i + 2)];\n        float32 a3 = x[(int64) (i + 3)];\n        float32 a4 = x[(int64) (i + 4)];\n        float32 a5 = x[(int64) (i + 5)];\n        float32 a6 = x[(int64) (i + 6)];\n        float32 a7 = x[(int64) (i + 7)];\n        float32 a8 = x[(int64) (i + 8)];\n        float32 a9 = x[(int64) (i + 9)];\n        float32 a10 = x[(int64) (i + 10)];\n        float32 a11 = x[(int64) (i + 11)];\n        float32 a12 = x[(int64) (i + 12)];\n        float32 a13 = x[(int64) (i + 13)];\n        float32 a14 = x[(int64) (i + 14)];\n        float32 a15 = x[(int64) (i + 15)];\n        float32 a16 = x[(int64) (i + 16)];\n        float32 a17 = x[(int64) (i + 17)];\n        float32 a18 = x[(int64) (i + 18)];\n        float32 a19 = x[(int64) (i + 19)];\n        float32 a20 = x[(int64) (i + 20)];\n        float32 a21 = x[(int64) (i + 21)];\n        float32 a22 = x[(int64) (i + 22)];\n        float32 a23 = x[(int64) (i + 23)];\n        float32 a24 = x[(int64) (i + 24)];\n        float32 a25 = x[(int64) (i + 25)];\n        float32 a26 = x[(int64) (i + 26)];\n        float32 a27 = x[(int64) (i + 27)];\n        float32 a28 = x[(int64) (i + 28)];\n        float32 a29 = x[(int64) (i + 29)];\n        float32 a30 = x[(int64) (i + 30)];\n        float32 a31 = x[(int64) (i + 31)];\n        float32 a32 = x[(int64) (i + 32)];\n        float32 a33 = x[(int64) (i + 33)];\n        float32 a34 = x[(int64) (i + 34)];\n        float32 a35 = x[(int64) (i + 35)];\n        float32 a36 = x[(int64) (i + 36)];\n        float32 a37 = x[(int64) (i + 37)];\n        float32 a38 = x[(int64) (i + 38)];\n        float32 a39 = x[(int64) (i + 39)];\n        float32 a40 = x[(int64) (i + 40)];\n        float32 a41 = x[(int64) (i + 41)];\n        float32 a42 = x[(int64) (i + 42)];\n        float32 a43 = x[(int64) (i + 43)];\n        float32 a44 = x[(int64) (i + 44)];\n        float32 a45 = x[(int64) (i + 45)];\n        float32 a46 = x[(int64) (i + 46)];\n        float32 a47 = x[(int64) (i + 47)];\n        float32 a48 = x[(int64) (i + 48)];\n        float32 a49 = x[(int64) (i + 49)];\n        float32 a50 = x[(int64) (i + 50)];\n        float32 a51 = x[(int64) (i + 51)];\n        float32 a52 = x[(int64) (i + 52)];\n        float32 a53 = x[(int64) (i + 53)];\n        float32 a54 = x[(int64) (i + 54)];\n        float32 a55 = x[(int64) (i + 55)];\n        float32 a56 = x[(int64) (i + 56)];\n        float32 a57 = x[(int64) (i + 57)];\n        float32 a58 = x[(int64) (i + 58)];\n        float32 a59 = x[(int64) (i + 59)];\n        float32 a60 = x[(int64) (i + 60)];\n        float32 a61 = x[(int64) (i + 61)];\n        float32 a62 = x[(int64) (i + 62)];\n        float32 a63 = x[(int64) (i + 63)];\n        float32 a64 = x[(int64) (i + 64)];\n        float32 a65 = x[(int64) (i + 65)];\n        float32 a66 = x[(int64) (i + 66)];\n        float32 a67 = x[(int64) (i + 67)];\n        float32 a68 = x[(int64) (i + 68)];\n        float32 a69 = x[(int64) (i + 69)];\n        float32 a70 = x[(int64) (i + 70)];\n        float32 a71 = x[(int64) (i + 71)];\n        float32 a72 = x[(int64) (i + 72)];\n        float32 a73 = x[(int64) (i + 73)];\n        float32 a74 = x[(int64) (i + 74)];\n        float32 a75 = x[(int64) (i + 75)];\n        float32 a76 = x[(int64) (i + 76)];\n        float32 a77 = x[(int64) (i + 77)];\n        float32 a78 = x[(int64) (i + 78)];\n        float32 a79 = x[(int64) (i + 79)];\n        float32 a80 = x[(int64) (i + 80)];\n        float32 a81 = x[(int64) (i + 81)];\n        float32 a82 = x[(int64) (i + 82)];\n        float32 a83 = x[(int64) (i + 83)];\n        float32 a84 = x[(int64) (i + 84)];\n        float32 a85 = x[(int64) (i + 85)];\n        float32 a86 = x[(int64) (i + 86)];\n        float32 a87 = x[(int64) (i + 87)];\n        float32 a88 = x[(int64) (i + 88)];\n        float32 a89 = x[(int64) (i + 89)];\n        float32 a90 = x[(int64) (i + 90)];\n        float32 a91 = x[(int64) (i + 91)];\n        float32 a92 = x[(int64) (i + 92)];\n        float32 a93 = x[(int64) (i + 93)];\n        float32 a94 = x[(int64) (i + 94)];\n        float32 a95 = x[(int64) (i + 95)];\n        float32 a96 = x[(int64) (i + 96)];\n        float32 a97 = x[(int64) (i + 97)];\n        float32 a98 = x[(int64) (i + 98)];\n        float32 a99 = x[(int64) (i + 99)];");
    put("USES", "a0 * a99 + a1 * a98 + a2 * a97 + a3 * a96 + a4 * a95 + a5 * a94 + a6 * a93 + a7 * a92 + a8 * a91 + a9 * a90 + a10 * a89 + a11 * a88 + a12 * a87 + a13 * a86 + a14 * a85 + a15 * a84 + a16 * a83 + a17 * a82 + a18 * a81 + a19 * a80 + a20 * a79 + a21 * a78 + a22 * a77 + a23 * a76 + a24 * a75 + a25 * a74 + a26 * a73 + a27 * a72 + a28 * a71 + a29 * a70 + a30 * a69 + a31 * a68 + a32 * a67 + a33 * a66 + a34 * a65 + a35 * a64 + a36 * a63 + a37 * a62 + a38 * a61 + a39 * a60 + a40 * a59 + a41 * a58 + a42 * a57 + a43 * a56 + a44 * a55 + a45 * a54 + a46 * a53 + a47 * a52 + a48 * a51 + a49 * a50 + a50 * a49 + a51 * a48 + a52 * a47 + a53 * a46 + a54 * a45 + a55 * a44 + a56 * a43 + a57 * a42 + a58 * a41 + a59 * a40 + a60 * a39 + a61 * a38 + a62 * a37 + a63 * a36 + a64 * a35 + a65 * a34 + a66 * a33 + a67 * a32 + a68 * a31 + a69 * a30 + a70 * a29 + a71 * a28 + a72 * a27 + a73 * a26 + a74 * a25 + a75 * a24 + a76 * a23 + a77 * a22 + a78 * a21 + a79 * a20 + a80 * a19 + a81 * a18 + a82 * a17 + a83 * a16 + a84 * a15 + a85 * a14 + a86 * a13 + a87 * a12 + a88 * a11 + a89 * a10 + a90 * a9 + a91 * a8 + a92 * a7 + a93 * a6 + a94 * a5 + a95 * a4 + a96 * a3 + a97 * a2 + a98 * a1 + a99 * a0");
    return s;
}

struct Built {
    int rc = -1;
    std::string log;
};

Built build(const std::string& source) {
    Built b;
    std::string bin = sourceRoot() + "/build/src/cajeta";
    static std::mt19937_64 rng(std::random_device{}());
    fs::path root = fs::temp_directory_path()
                  / ("cajeta_nvptx_never_" + std::to_string(rng()));
    fs::create_directories(root / "src" / "test");
    fs::create_directories(root / "out");
    std::ofstream(root / "src" / "test" / "M.cajeta") << source;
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
    return fs::exists(sourceRoot() + "/build/src/cajeta") && !findPtxas().empty();
}

}  // namespace

// The arithmetic, at the figures measured on the card.
TEST(NvptxBlockNeverLaunches, aFullBlockOverTheRegisterFileIsNamed) {
    EXPECT_TRUE(fullBlockOverRegisterFile(116, 1024));
    EXPECT_TRUE(fullBlockOverRegisterFile(136, 512));
}

TEST(NvptxBlockNeverLaunches, aFullBlockThatFitsIsNot) {
    EXPECT_FALSE(fullBlockOverRegisterFile(128, 512));   // exactly the file: gemm256 launches
    EXPECT_FALSE(fullBlockOverRegisterFile(116, 256));
    EXPECT_FALSE(fullBlockOverRegisterFile(255, 256));
    EXPECT_FALSE(fullBlockOverRegisterFile(0, 1024));    // no report
    EXPECT_FALSE(fullBlockOverRegisterFile(116, 0));     // no stated block
}

// FIRES: the build fails naming the kernel, the block and the registers.
TEST(NvptxBlockNeverLaunches, aKernelWhoseStatedBlockCannotLaunchFailsTheBuild) {
    if (!canBuild()) GTEST_SKIP() << "compiler binary or ptxas not found";
    Built b = build(fat("1024"));
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] fat: no nvptx device code"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("a full block of 1024 threads"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("can never launch"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
}

// DOES NOT FIRE: the same kernel at a block that fits builds.
TEST(NvptxBlockNeverLaunches, theSameKernelAtABlockThatFitsBuilds) {
    if (!canBuild()) GTEST_SKIP() << "compiler binary or ptxas not found";
    Built b = build(fat("256"));
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("can never launch"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
}
