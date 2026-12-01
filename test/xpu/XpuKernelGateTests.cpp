//
// The xpu kernel gate (xpu-kernel-adaptor 4.1.2 / 4.1.3 / 4.2.2 / 4.2.3).
//
// THE RULE, decided by Julian 2026-09-25 ("Unit 4: make it an error"): a
// @Kernel that produces no device code for a backend the build declares
// FAILS THE BUILD, by name, with the backend and the lowering's reason --
// or it names the plan item holding it, `@Unlowered(backend = "cpu",
// tracked = "xpu-kernel-adaptor 4.2.1")`, and is then a countable note. The
// same rule as the device-skip gate (1.6.5) and the kernel census (Unit 6),
// applied where the kernels go missing rather than where the tests do; and
// like both, a held kernel that starts lowering is STALE and fails until
// its declaration is removed, so the inventory cannot outlive its cause.
//
// The lines are the compiler binary's, read off a real build, because the
// verdict is the build's exit code and the JIT harness (which sweeps by
// default) cannot testify to that. `CAJETA_XPU_KERNEL_GATE=warn` demotes
// the gate for a sweep, the §5.5 switch pattern of the ownership checks.
//
#include "gtest/gtest.h"
#include "../PortableEnv.h"
#include "../jit/JitTestHelper.h"
#include "cajeta/error/Exception.h"
#include "cajeta/xpu/amd/AmdgpuBackend.h"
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

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

// A kernel the cpu backend cannot lower (a heap allocation inside the body,
// the construct XpuCpuVectorLadderTests' unlowerable probe uses) and one it
// can, in one file, so 4.1.3 is testable: the gate names the one and not
// the other. `ann` goes on the unlowerable kernel, `goodAnn` on the other.
std::string program(const std::string& ann, const std::string& goodAnn = "") {
    return
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel\n" + ann +
        "    public static void bad(KernelBuffer<int32> out) {\n"
        "        uint32 g = KernelThread.globalIdX();\n"
        "        if (g < 1) {\n"
        "            int32[] scratch #= heap int32[4];\n"
        "            scratch[0] = 7;\n"
        "            out[0] = scratch[0];\n"
        "        }\n"
        "    }\n"
        "    @Kernel\n" + goodAnn +
        "    public static void good(KernelBuffer<float32> y, float32 a, uint32 n) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        if (i < n) { y[i] = a * y[i]; }\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

struct Built {
    int rc = -1;
    std::string log;
};

Built build(const std::string& source, const std::string& backend,
            const std::string& envPrefix = "", const std::string& flags = "") {
    Built b;
    std::string bin = sourceRoot() + "/build/src/cajeta";
    if (!fs::exists(bin)) return b;
    static std::mt19937_64 rng(std::random_device{}());
    fs::path root = fs::temp_directory_path()
                  / ("cajeta_xpu_gate_" + std::to_string(rng()));
    fs::create_directories(root / "src" / "test");
    fs::create_directories(root / "out");
    std::ofstream(root / "src" / "test" / "M.cajeta") << source;
    std::string cmd = envPrefix + "\"" + bin + "\" --emit=obj --xpu-backend=" + backend + flags
        + " test.M.main \"" + (root / "src").string() + "\" \""
        + (root / "out").string() + "\" > \"" + (root / "build.log").string()
        + "\" 2>&1";
    int raw = std::system(cmd.c_str());
#if defined(_WIN32)
    b.rc = raw;
#else
    b.rc = WIFEXITED(raw) ? WEXITSTATUS(raw) : raw;
#endif
    b.log = readFile(root / "build.log");
    std::error_code ec;
    fs::remove_all(root, ec);
    return b;
}

bool haveCompiler() { return fs::exists(sourceRoot() + "/build/src/cajeta"); }

const char* TRACKED = "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 4.2.1\")\n";

}  // namespace

// 4.1.2: the diagnostic names the kernel AND the target; 4.2.2 / 4.2.3: it
// is an error and the build fails. 4.1.3: it does not fire on the rest of
// the file.
TEST(XpuKernelGate, anUnloweredKernelFailsTheBuildByName) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(""), "cpu");
    EXPECT_NE(b.rc, 0) << "a kernel with no cpu device code must fail the build:\n" << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] bad: no cpu device code"),
              std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped] good"), std::string::npos)
        << "the lowerable kernel in the same file must not be named:\n" << b.log;
    // The remedy is in the message: the declaration that holds it.
    EXPECT_NE(b.log.find("@Unlowered("), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
}

// xpu-kernel-independence 4.2.1.3 (spec §2.3): a kernel that lowers on NO
// backend of a build that declares two fails the build, named once per
// backend, and the kernel beside it that lowers on both is not named.
TEST(XpuKernelGate, aKernelThatLowersOnNoBackendFailsTheBuildOnEach) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    // Without ptxas the nvptx leg of the build has its own skip, not the
    // gate's, and the lines this test reads are not written (proton, 2026-10-05).
    if (cajeta::xpu::nvidia::findPtxas().empty()) GTEST_SKIP() << "ptxas not found";
    Built b = build(program(""), "cpu,nvptx");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] bad: no cpu device code"), std::string::npos)
        << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] bad: no nvptx device code"), std::string::npos)
        << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped] good"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_KERNEL_GATE"), std::string::npos) << b.log;
}

// The tracked escape: the kernel names the plan item holding it and the
// build passes with a NOTE that carries the item, the census's countable
// shape (`[tracked: <item>]`, the 1.6.5 spelling).
TEST(XpuKernelGate, aTrackedUnloweredKernelIsANoteNamingTheItem) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] bad: no cpu device code"),
              std::string::npos) << b.log;
    EXPECT_NE(b.log.find("[tracked: xpu-kernel-adaptor 4.2.1]"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

// spirv-kernel-parity 7.1.1: a build that holds kernels ends with a count per backend
// and tracking item, so a hold is never only a note in the middle of the log.
TEST(XpuKernelGate, aBuildWithAHeldKernelEndsWithTheHoldCount) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    const std::string line =
        "cajeta: note: [xpu-kernel-holds] cpu: 1 held (xpu-kernel-adaptor 4.2.1: 1)";
    auto at = b.log.find(line);
    ASSERT_NE(at, std::string::npos) << b.log;
    EXPECT_GT(at, b.log.find("[xpu-kernel-skipped] bad")) << "the count comes after the notes:\n"
                                                          << b.log;
}

// STALE: a held kernel that lowers now fails until the declaration goes,
// exactly as a tracked census skip that starts running does.
TEST(XpuKernelGate, aStaleUnloweredDeclarationFailsTheBuild) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED, TRACKED), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] good: STALE"), std::string::npos)
        << "`good` lowers on cpu, so its @Unlowered(backend = \"cpu\") is stale:\n" << b.log;
    // The genuinely held one is still a note beside it.
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] bad"), std::string::npos) << b.log;
}

// The declaration is per backend: holding a kernel on nvptx says nothing
// about cpu, where it still fails.
TEST(XpuKernelGate, aDeclarationForAnotherBackendDoesNotHold) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(
        "    @Unlowered(backend = \"nvptx\", tracked = \"xpu-kernel-adaptor 4.2.1\")\n"), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] bad"), std::string::npos) << b.log;
}

// hostWaveBelow = N: the hold is conditional on the cpu host's own wave (8 on
// AVX2, 16 on AVX-512). Found 2026-09-30: the id down-combine kernels
// vectorize at a declared 32 lanes on a 16-wide host and not on an 8-wide
// one, so an unconditional hold was right on one box and STALE on the other.
// Both arms, whatever this host is: a bound above every host holds (a note),
// a bound of 2 holds nowhere (the error), and neither claims the host's width.
TEST(XpuKernelGate, aHoldBelowAHostWaveAboveThisHostHolds) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(
        "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 4.2.1.13\", "
        "hostWaveBelow = 1024)\n"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] bad"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

TEST(XpuKernelGate, aHoldBelowAHostWaveThisHostReachesDoesNotHold) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(
        "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 4.2.1.13\", "
        "hostWaveBelow = 2)\n"), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] bad"), std::string::npos) << b.log;
}

// And the stale side: a lowerable kernel held with a bound this host reaches
// is not STALE, because the hold does not apply here.
TEST(XpuKernelGate, aConditionalHoldThisHostReachesIsNotStale) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED,
        "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 4.2.1.13\", "
        "hostWaveBelow = 2)\n"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
}

// Below its bound a conditional hold PERMITS lowering; it does not demand
// that the kernel fail. Found 2026-10-03: on an Intel AVX-512 host tuned to
// prefer 256-bit vectors (GitHub's ubuntu-latest), the host wave reads 8, so
// hostWaveBelow = 16 applied, yet the id down-combine kernels lowered at 32
// lanes using AVX-512's 32 registers. The gate called the hold STALE, and
// cajeta-llm 0.1.0 failed to build there (cajeta-cabra CI 37129095762).
// Reproduced on Phoenix with CAJETA_XPU_CPU_MCPU=icelake-server and
// +prefer-256-bit. A conditional hold is stale nowhere: below N either
// outcome is allowed, and at or above N it does not apply.
TEST(XpuKernelGate, aConditionalHoldBelowItsBoundAllowsTheKernelToLower) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED,
        "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 4.2.1.13\", "
        "hostWaveBelow = 1024)\n"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
}

// Every failing kernel is named before the build fails, so a build with 53
// of them reports 53 rather than the first.
TEST(XpuKernelGate, everyUnloweredKernelIsNamedBeforeTheBuildFails) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    std::string src = program("");
    // A second unlowerable kernel, untracked too.
    src.replace(src.find("    @Kernel\n    public static void good"), 0,
        "    @Kernel\n"
        "    public static void bad2(KernelBuffer<int32> out) {\n"
        "        uint32 g = KernelThread.globalIdX();\n"
        "        if (g < 1) {\n"
        "            int32[] scratch #= heap int32[4];\n"
        "            scratch[0] = 9;\n"
        "            out[0] = scratch[0];\n"
        "        }\n"
        "    }\n");
    Built b = build(src, "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] bad:"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] bad2:"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("2 kernel(s)"), std::string::npos)
        << "the closing error counts them:\n" << b.log;
}

// The sweep switch: CAJETA_XPU_KERNEL_GATE=warn demotes the error to a
// warning and the build passes. Never the default.
TEST(XpuKernelGate, theSweepSwitchDemotesTheGateToAWarning) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(""), "cpu",
                    cajeta_env_prefix({{"CAJETA_XPU_KERNEL_GATE", "warn"}}));
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: warning: [xpu-kernel-skipped] bad: no cpu device code"),
              std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

// The sweep switch demotes a STALE hold too. The cpu backend's wave width
// follows the host's SIMD width, so a hold written on an AVX2 host is stale on
// an AVX-512 one, and a sweep there must still build.
TEST(XpuKernelGate, theSweepSwitchDemotesAStaleHoldToAWarning) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(TRACKED, TRACKED), "cpu",
                    cajeta_env_prefix({{"CAJETA_XPU_KERNEL_GATE", "warn"}}));
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: warning: [xpu-kernel-skipped] good: STALE"),
              std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

// The JIT harness sweeps by default (a dozen suites deliberately compile a
// kernel a backend refuses and probe the refused LAUNCH), and gates when a
// test asks, so the in-process failure is testable too.
TEST(XpuKernelGate, theJitHarnessSweepsUnlessAskedToGate) {
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    testing::internal::CaptureStderr();
    auto jit = CajetaJit::compile(program(""), "test.M", o);
    std::string err = testing::internal::GetCapturedStderr();
    ASSERT_NE(jit, nullptr) << err;
    EXPECT_NE(err.find("cajeta: warning: [xpu-kernel-skipped] bad: no cpu device code"),
              std::string::npos) << err;

    o.xpuKernelGateErrors = true;
    testing::internal::CaptureStderr();
    bool threw = false;
    try {
        auto gated = CajetaJit::compile(program(""), "test.M", o);
        (void) gated;
    } catch (cajeta::Exception& e) {
        threw = true;
        EXPECT_EQ(e.getErrorId(), "CAJETA_ERROR_XPU_KERNEL_GATE");
    }
    err = testing::internal::GetCapturedStderr();
    EXPECT_TRUE(threw) << "the gated compile must throw:\n" << err;
    EXPECT_NE(err.find("cajeta: error: [xpu-kernel-skipped] bad"), std::string::npos) << err;

    // And the tracked form passes the gated compile as a note.
    testing::internal::CaptureStderr();
    auto held = CajetaJit::compile(program(TRACKED), "test.M", o);
    err = testing::internal::GetCapturedStderr();
    ASSERT_NE(held, nullptr) << err;
    EXPECT_NE(err.find("[tracked: xpu-kernel-adaptor 4.2.1]"), std::string::npos) << err;
}

namespace {

std::string ldsProgram(const std::string& ann) {
    return
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "import cajeta.xpu.Shared;\n"
        "public class M {\n"
        "    @Kernel\n" + ann +
        "    public static void big(KernelBuffer<int32> out) {\n"
        "        Shared<int8> s = shared int8[70000];\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        s[i] = (int8) i;\n"
        "        out[i] = (int32) s[69999 - i];\n"
        "    }\n"
        "    @Kernel\n"
        "    public static void good(KernelBuffer<float32> y, float32 a, uint32 n) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        if (i < n) { y[i] = a * y[i]; }\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

const char* AMD_HELD = "    @Unlowered(backend = \"amdgpu\", tracked = \"xpu-kernel-adaptor 1.8.3\")\n";

}  // namespace

// A kernel whose static shared memory is over the part's per-workgroup limit has no usable
// amdgpu device code: its hold stays valid, and an unheld one fails the build by name.
TEST(XpuKernelGate, aKernelOverTheSharedMemoryLimitKeepsItsAmdgpuHold) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    if (cajeta::xpu::amd::findLld().empty()) GTEST_SKIP() << "ld.lld not found";
    Built b = build(ldsProgram(AMD_HELD), "amdgpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] big: no amdgpu device code"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("70000 bytes of shared memory"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped] good"), std::string::npos) << b.log;
}

TEST(XpuKernelGate, anUnheldKernelOverTheSharedMemoryLimitFailsTheBuild) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    if (cajeta::xpu::amd::findLld().empty()) GTEST_SKIP() << "ld.lld not found";
    Built b = build(ldsProgram(""), "amdgpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] big: no amdgpu device code"), std::string::npos) << b.log;
}

namespace {

std::string ldsProgramOf(unsigned bytes, const std::string& ann) {
    std::string p = ldsProgram(ann);
    const std::string n = std::to_string(bytes), last = std::to_string(bytes - 1);
    p.replace(p.find("70000"), 5, n);
    p.replace(p.find("69999"), 5, last);
    return p;
}

const char* VK_HELD = "    @Unlowered(backend = \"vulkan\", tracked = \"gpu-kernel-parity 16.2.1\")\n";

}  // namespace

// gpu-kernel-parity 16.1.1: on vulkan a kernel whose shared memory exceeds 64 KB, the most any
// targeted Vulkan device offers, is refused at build by name; a hold keeps it a note.
TEST(XpuKernelGate, aVulkanKernelOverTheSharedMemoryCeilingKeepsItsHold) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(ldsProgram(VK_HELD), "vulkan");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] big: no vulkan device code"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("70000 bytes of shared memory"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("65536"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped] good"), std::string::npos) << b.log;
}

TEST(XpuKernelGate, anUnheldVulkanKernelOverTheSharedMemoryCeilingFailsTheBuild) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(ldsProgram(""), "vulkan");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: error: [xpu-kernel-skipped] big: no vulkan device code"), std::string::npos) << b.log;
}

TEST(XpuKernelGate, aVulkanKernelUnderTheSharedMemoryCeilingBuilds) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(ldsProgramOf(60000, ""), "vulkan");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped]"), std::string::npos) << b.log;
}

// diagnostic-location 4.2.1: under --diag-format=json the refusal is a diagnostic at the kernel's
// declaration whose artifact names the kernel and its backend, with no stray text line.
TEST(XpuKernelGate, theRefusalIsAKernelArtifactAtItsDeclarationUnderJson) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(program(""), "cpu", "", " --diag-format=json");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("/src/test/M.cajeta\",\"line\":6,"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("\"at\":\"artifact\",\"artifact\":{\"kind\":\"kernel\",\"name\":\"bad\","
                         "\"target\":\"cpu\"}"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error: [xpu-kernel-skipped]"), std::string::npos) << b.log;
}

// 4.2.1: the shared-memory refusal names the arch that cannot hold the kernel.
TEST(XpuKernelGate, theSharedMemoryRefusalNamesTheArchUnderJson) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    if (cajeta::xpu::amd::findLld().empty()) GTEST_SKIP() << "ld.lld not found";
    Built b = build(ldsProgram(""), "amdgpu", "", " --diag-format=json");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("\"artifact\":{\"kind\":\"kernel\",\"name\":\"big\",\"target\":\"amdgpu/gfx"),
              std::string::npos) << b.log;
}

// hold = true: the backend does not ATTEMPT the kernel. A plain @Unlowered is a
// gate declaration (it tracks a decline the compiler reaches on its own and
// reads STALE when the kernel lowers); it never stopped a lowering, so a
// kernel whose lowering hangs (iq3xxsF16CoopIdN64Kernel's cpu wrapper in VPlan
// CSE, xpu-kernel-adaptor 6.4.16, 2026-10-08) could not be held by it. With
// hold = true the kernel is skipped before lowering, reported as the tracked
// note, and is never stale, because nothing was tried.
TEST(XpuKernelGate, aHoldBeforeLoweringSkipsTheKernelAndIsNeverStale) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    const char* HOLD = "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 6.4.16\", hold = true)\n";
    Built b = build(program(HOLD, HOLD), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] good: no cpu device code"),
              std::string::npos) << "`good` lowers on cpu, yet hold = true must skip it:\n" << b.log;
    EXPECT_NE(b.log.find("held before lowering"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("[tracked: xpu-kernel-adaptor 6.4.16]"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

// The same hold on the GPU backends. Until 2026-10-10 only the cpu registration
// asked, so a hold on an amdgpu kernel that lowered (QkTile<64,...>, which
// spills 100 bytes on gfx1151 and is pruned there) still lowered, still
// spilled, and read STALE (xpu-tile-shape-selection 4.9.1).
TEST(XpuKernelGate, aHoldBeforeLoweringSkipsTheKernelOnEveryGpuBackend) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    for (const char* be : {"amdgpu", "nvptx", "vulkan"}) {
        const std::string hold = std::string("    @Unlowered(backend = \"") + be
            + "\", tracked = \"xpu-tile-shape-selection 4.9.1\", hold = true)\n";
        Built b = build(program(hold, hold), be);
        EXPECT_EQ(b.rc, 0) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find(std::string("cajeta: note: [xpu-kernel-skipped] good: no ") + be
                             + " device code"), std::string::npos)
            << be << ": `good` lowers, yet hold = true must skip it:\n" << b.log;
        EXPECT_NE(b.log.find("held before lowering"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("[tracked: xpu-tile-shape-selection 4.9.1]"), std::string::npos)
            << be << ":\n" << b.log;
        EXPECT_EQ(b.log.find("STALE"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_EQ(b.log.find("xpu-kernel-spill"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << be << ":\n" << b.log;
    }
}

// mayLower = true: the hold is PER INSTANTIATION. One @Unlowered on a class
// template's kernel method covers every instantiation, and they differ:
// QkTile<128,...> needs 73 KB of LDS and is declined on amdgpu, QkTile<64,...>
// fits and lowers, so the plain hold read STALE on the second (proton,
// gfx1151, 2026-10-08). With mayLower the decline is the tracked note and a
// lowering is not stale.
TEST(XpuKernelGate, aHoldThatMayLowerIsNotStaleWhenTheKernelLowers) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    const char* MAY = "    @Unlowered(backend = \"cpu\", tracked = \"xpu-kernel-adaptor 1.8.3\", mayLower = true)\n";
    Built b = build(program(MAY, MAY), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("STALE"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("cajeta: note: [xpu-kernel-skipped] bad: no cpu device code"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("[tracked: xpu-kernel-adaptor 1.8.3]"), std::string::npos) << b.log;
    EXPECT_EQ(b.log.find("cajeta: error:"), std::string::npos) << b.log;
}

// A launch of a kernel with no Vulkan device code is refused and throws, as on the other
// backends. It used to print a line and return, so the caller read its buffers as results.
TEST(XpuKernelGate, aVulkanLaunchWithNoDeviceCodeIsRefused) {
    if (!cajeta::xpu::test::vulkanAvailable()) GTEST_SKIP() << "no Vulkan device";
    const std::string src =
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelStream;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel\n"
        "    @Unlowered(backend = \"vulkan\", tracked = \"xpu-kernel-adaptor 4.2.2\", hold = true)\n"
        "    public static void held(KernelBuffer<int32> out) {\n"
        "        out[KernelThread.globalIdX()] = 7;\n"
        "    }\n"
        "    public static int32 run() {\n"
        "        KernelBuffer<int32> o = heap KernelBuffer<int32>(64);\n"
        "        KernelStream s #= KernelStream.current();\n"
        "        try {\n"
        "            held.launch(s, grid: [1], block: [64])(o);\n"
        "            s.sync();\n"
        "        } catch (Exception e) {\n"
        "            return 2;\n"
        "        }\n"
        "        return 1;\n"
        "    }\n"
        "}\n";
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Spirv};
    auto jit = CajetaJit::compile(src, "test.M", o);
    ASSERT_NE(jit, nullptr);
    auto run = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(run, nullptr);
    testing::internal::CaptureStderr();
    int32_t r = run();
    std::string err = testing::internal::GetCapturedStderr();
    EXPECT_EQ(r, 2) << "the launch of a kernel with no Vulkan code returned normally:\n" << err;
}

namespace {

std::string costProgram(const std::string& ann) {
    return
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel\n" + ann +
        "    public static void scale(KernelBuffer<float32> y, float32 a) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        y[i] = a * y[i];\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

// The same kernel over an int8 buffer, with `params` in place of its parameter list.
std::string storedProgram(const std::string& params) {
    return
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel\n"
        "    public static void unpack(" + params + ") {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        y[i] = (float32) (((int32) w[i] & 15) * 2);\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

}  // namespace

// xpu-tile-manifest 4.1.5: there is no author-declared cost (D6). A kernel carrying @Cost fails
// the build at its declaration, on any backend, naming the decision.
TEST(XpuKernelCost, anAuthorDeclaredCostFailsTheBuildNamingD6) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    for (const char* be : {"cpu", "amdgpu"}) {
        Built b = build(costProgram("    @Cost(bytes = 8)\n"), be);
        EXPECT_NE(b.rc, 0) << be << ": a kernel declaring @Cost must fail the build:\n" << b.log;
        EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_AUTHOR_COST"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("scale"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("D6"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("M.cajeta:7:"), std::string::npos)
            << be << ": the error is located at the kernel:\n" << b.log;
    }
}

TEST(XpuKernelCost, aKernelWithoutCostBuilds) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(costProgram(""), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_AUTHOR_COST"), std::string::npos) << b.log;
}

// xpu-tile-manifest 4.2.2: @Stored states a KernelBuffer's payload width, between 1 and its element's.
TEST(XpuKernelCost, aStoredWidthOnABufferBuilds) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(storedProgram("KernelBuffer<float32> y, @Stored(bits = 4) KernelBuffer<int8> w"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_STORED_WIDTH"), std::string::npos) << b.log;
}

TEST(XpuKernelCost, aStoredWidthOffABufferOrPastItsElementFailsTheBuild) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    for (const char* params :
            {"KernelBuffer<float32> y, KernelBuffer<int8> w, @Stored(bits = 4) uint32 n",
             "KernelBuffer<float32> y, @Stored(bits = 16) KernelBuffer<int8> w",
             "KernelBuffer<float32> y, @Stored(bits = 0) KernelBuffer<int8> w"}) {
        Built b = build(storedProgram(params), "cpu");
        EXPECT_NE(b.rc, 0) << params << ":\n" << b.log;
        EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_STORED_WIDTH"), std::string::npos) << params << ":\n" << b.log;
        EXPECT_NE(b.log.find("M.cajeta:6:"), std::string::npos)
            << params << ": the error is located at the kernel:\n" << b.log;
    }
}

namespace {

// costProgram's kernel declared `@Kernel(<args>)`.
std::string targetsProgram(const std::string& args) {
    return
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel(" + args + ")\n"
        "    public static void scale(KernelBuffer<float32> y, float32 a) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        y[i] = a * y[i];\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

}  // namespace

// xpu-kernel-targets 1.1.2 (spec 2.3): a target that is no backend fails the build on any
// backend, at the kernel, naming the kernel and the name.
TEST(XpuKernelTargets, anUnknownTargetFailsTheBuildNamingTheKernelAndTheName) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    for (const char* be : {"cpu", "amdgpu"}) {
        Built b = build(targetsProgram("targets = {\"gpu\", \"tpu\"}"), be);
        EXPECT_NE(b.rc, 0) << be << ": an unknown target must fail the build:\n" << b.log;
        EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_UNKNOWN_TARGET"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("'tpu'"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("'scale'"), std::string::npos) << be << ":\n" << b.log;
        EXPECT_NE(b.log.find("M.cajeta:6:"), std::string::npos)
            << be << ": the error is located at the kernel:\n" << b.log;
    }
}

// The twin: known targets build.
TEST(XpuKernelTargets, knownTargetsBuild) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(targetsProgram("targets = {\"cpu\", \"gpu\"}"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_UNKNOWN_TARGET"), std::string::npos) << b.log;
}

namespace {

// program()'s pair, with `bad` declared `@Kernel(<badArgs>)`: a kernel no backend can lower.
std::string targetedPair(const std::string& badArgs) {
    std::string src = program("");
    const std::string from = "    @Kernel\n    public static void bad(";
    src.replace(src.find(from), from.size(), "    @Kernel(" + badArgs + ")\n    public static void bad(");
    return src;
}

// A cooperative-matrix kernel the cpu backend lowers onto its software tile-matmul, noting it
// as [mma-tiering], declared `@Kernel(<args>)`, beside a plain kernel.
std::string coopProgram(const std::string& args) {
    return
        "package test;\n"
        "import cajeta.xpu.CooperativeMatrix;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel(" + args + ")\n"
        "    public static void tile(KernelBuffer<float32> c) {\n"
        "        CooperativeMatrix<float32,16,16,0> acc;\n"
        "        acc.splat(1.0f);\n"
        "        acc.store(c, 0, 0, 16);\n"
        "    }\n"
        "    @Kernel\n"
        "    public static void good(KernelBuffer<float32> y, float32 a, uint32 n) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        if (i < n) { y[i] = a * y[i]; }\n"
        "    }\n"
        "    public static void main(String[] args) { }\n"
        "}\n";
}

}  // namespace

// xpu-kernel-targets 2.1.1 (spec 3.4): a GPU-only kernel is not attempted on the cpu backend:
// the build passes though no backend can lower it, and nothing names it.
TEST(XpuKernelTargets, aGpuKernelIsNotAttemptedOnTheCpu) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(targetedPair("targets = {\"gpu\"}"), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("bad"), std::string::npos) << b.log;
}

// 2.1.1: and no cooperative-matrix lowering, so no [mma-tiering] note and no vectorize pass.
TEST(XpuKernelTargets, aGpuCoopKernelCostsTheCpuBuildNothing) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built on = build(coopProgram(""), "cpu", "CAJETA_XPU_CPU_VECTORIZE_TRACE=1 ");
    ASSERT_EQ(on.rc, 0) << on.log;
    ASSERT_NE(on.log.find("[mma-tiering]"), std::string::npos)
        << "the instrument: an untargeted coop kernel notes its cpu software path:\n" << on.log;
    ASSERT_NE(on.log.find("tile"), std::string::npos) << on.log;
    Built off = build(coopProgram("targets = {\"gpu\"}"), "cpu", "CAJETA_XPU_CPU_VECTORIZE_TRACE=1 ");
    EXPECT_EQ(off.rc, 0) << off.log;
    EXPECT_EQ(off.log.find("[mma-tiering]"), std::string::npos) << off.log;
    EXPECT_EQ(off.log.find("tile"), std::string::npos) << off.log;
    EXPECT_NE(off.log.find("[vectorize] "), std::string::npos)
        << "`good` still vectorises:\n" << off.log;
}

// 2.1.2: a cpu-only kernel is not attempted on any GPU backend.
TEST(XpuKernelTargets, aCpuKernelIsNotAttemptedOnAGpu) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    for (const char* be : {"amdgpu", "nvptx", "vulkan"}) {
        if (std::string(be) == "nvptx" && cajeta::xpu::nvidia::findPtxas().empty()) continue;
        Built b = build(targetedPair("targets = {\"cpu\"}"), be);
        EXPECT_EQ(b.rc, 0) << be << ":\n" << b.log;
        EXPECT_EQ(b.log.find("bad"), std::string::npos) << be << ":\n" << b.log;
    }
}

// 2.1.3: on its own targets the kernel is still attempted, and still gated.
TEST(XpuKernelTargets, aKernelIsStillAttemptedOnItsTargets) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(targetedPair("targets = {\"cpu\", \"gpu\"}"), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] bad: no cpu device code"), std::string::npos) << b.log;
    Built a = build(targetedPair("targets = {\"amdgpu\"}"), "cpu,amdgpu");
    EXPECT_NE(a.rc, 0) << a.log;
    EXPECT_NE(a.log.find("[xpu-kernel-skipped] bad: no amdgpu device code"), std::string::npos) << a.log;
    EXPECT_EQ(a.log.find("[xpu-kernel-skipped] bad: no cpu device code"), std::string::npos) << a.log;
}

namespace {

// costProgram's kernel declared `@Kernel(<args>)` with `unlowered` (a full annotation line) under it.
std::string heldProgram(const std::string& args, const std::string& unlowered) {
    std::string src = targetsProgram(args);
    const std::string at = "    public static void scale(";
    src.insert(src.find(at), unlowered);
    return src;
}

std::string hold(const std::string& backends) {
    return "    @Unlowered(backend = " + backends + ", tracked = \"xpu-kernel-targets 4\", hold = true)\n";
}

}  // namespace

// xpu-kernel-targets 4.1.1 (spec 2.6): @Unlowered naming a backend outside the kernel's targets
// is an error naming both, since the kernel is never attempted there.
TEST(XpuKernelTargets, anUnloweredOutsideTheTargetsFailsTheBuildNamingBoth) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(heldProgram("targets = {\"cpu\"}", hold("\"vulkan\"")), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_UNLOWERED_OFF_TARGET"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("'scale'"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("'vulkan'"), std::string::npos) << b.log;
}

// The twin: inside the targets it composes.
TEST(XpuKernelTargets, anUnloweredInsideTheTargetsBuilds) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(heldProgram("targets = {\"gpu\"}", hold("\"vulkan\"")), "cpu");
    EXPECT_EQ(b.rc, 0) << b.log;
    EXPECT_EQ(b.log.find("CAJETA_ERROR_XPU_UNLOWERED_OFF_TARGET"), std::string::npos) << b.log;
}

// 4.1.2 (spec 5.1): a hold that amounts to a targets declaration notes the declaration to use;
// a tracked hold on one GPU backend does not.
TEST(XpuKernelTargets, aHoldThatIsATargetsDeclarationNotesIt) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built gpus = build(heldProgram("", hold("{\"vulkan\", \"nvptx\", \"amdgpu\"}")), "cpu");
    EXPECT_EQ(gpus.rc, 0) << gpus.log;
    EXPECT_NE(gpus.log.find("note: [xpu-kernel-targets] scale:"), std::string::npos) << gpus.log;
    EXPECT_NE(gpus.log.find("@Kernel(targets = {\"cpu\"})"), std::string::npos) << gpus.log;
    Built cpu = build(heldProgram("", hold("\"cpu\"")), "cpu");
    EXPECT_EQ(cpu.rc, 0) << cpu.log;
    EXPECT_NE(cpu.log.find("@Kernel(targets = {\"gpu\"})"), std::string::npos) << cpu.log;
    Built one = build(heldProgram("", hold("\"vulkan\"")), "cpu");
    EXPECT_EQ(one.rc, 0) << one.log;
    EXPECT_EQ(one.log.find("[xpu-kernel-targets]"), std::string::npos) << one.log;
}

// xpu-kernel-targets 5.1.1: @Backend is retired; on a kernel it is an error pointing at
// @Kernel(targets).
TEST(XpuKernelTargets, aRetiredBackendAnnotationFailsTheBuildPointingAtTargets) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    Built b = build(heldProgram("", "    @Backend(\"nvidia\")\n"), "cpu");
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("CAJETA_ERROR_XPU_BACKEND_RETIRED"), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("@Kernel(targets = "), std::string::npos) << b.log;
    EXPECT_NE(b.log.find("'scale'"), std::string::npos) << b.log;
}

namespace {

// The `ms=` of `kernel`'s [vectorize] trace line in `log`, or -1.
double vectorizeMs(const std::string& log, const std::string& kernel) {
    const std::string at = "[vectorize] " + kernel + " ";
    size_t p = log.find(at);
    if (p == std::string::npos) return -1;
    size_t ms = log.find("ms=", p);
    size_t eol = log.find('\n', p);
    if (ms == std::string::npos || ms > eol) return -1;
    return std::atof(log.c_str() + ms + 3);
}

}  // namespace

// xpu-kernel-targets 7.1.2 (spec 4.1): a prefetch loop vectorises in proportion to its size.
// The twin carries block b + 1's loads across the loop and is 13% larger; LoopVectorize's
// simplifyRecipes took 65x as long on it (16.1 s against 0.25 s), walking to the plan's
// entry once per recipe. Both kernels build in one compile, so the ratio holds under load.
TEST(XpuKernelTargets, aPrefetchLoopVectorizesInProportionToItsSize) {
    if (!haveCompiler()) GTEST_SKIP() << "compiler binary not built";
    const std::string src = readFile(fs::path(sourceRoot()) / "test/xpu/fixtures/test/M.cajeta");
    ASSERT_FALSE(src.empty());
    Built b = build(src, "cpu", "CAJETA_XPU_CPU_VECTORIZE_TRACE=1 ", " --release");
    ASSERT_EQ(b.rc, 0) << b.log.substr(0, 4000);
    const double plain = vectorizeMs(b.log, "q4kQ8WaveMatVecKernel");
    const double pf = vectorizeMs(b.log, "q4kQ8WavePfMatVecKernel");
    ASSERT_GT(plain, 0) << b.log.substr(0, 4000);
    ASSERT_GT(pf, 0) << b.log.substr(0, 4000);
    EXPECT_LT(pf, 4 * plain + 250) << "prefetch " << pf << " ms, plain " << plain << " ms";
}

// cajeta-ml-gpu 1.1.4 (spec 2.2): a generic kernel that cannot lower fails the build once per
// instantiation, each named with its type, on the backend that refused it.
TEST(XpuGenericKernel, anInstantiationThatCannotLowerFailsTheBuildByName) {
    const std::string src =
        "package test;\n"
        "import cajeta.xpu.KernelBuffer;\n"
        "import cajeta.xpu.KernelStream;\n"
        "import cajeta.xpu.KernelThread;\n"
        "public class M {\n"
        "    @Kernel\n"
        "    public static void scratchK<E>(KernelBuffer<E> y, KernelBuffer<E> x, uint32 n) {\n"
        "        uint32 i = KernelThread.globalIdX();\n"
        "        if (i < n) {\n"
        "            int32[] scratch #= heap int32[4];\n"
        "            scratch[0] = 7;\n"
        "            y[i] = x[i];\n"
        "        }\n"
        "    }\n"
        "    public static void run<E>(KernelBuffer<E> y, KernelBuffer<E> x, uint32 n) {\n"
        "        KernelStream s #= KernelStream.current();\n"
        "        scratchK.launch(s, grid: [1], block: [64])(y, x, n);\n"
        "        s.sync();\n"
        "    }\n"
        "    public static void main(String[] args) {\n"
        "        KernelBuffer<float32> a = heap KernelBuffer<float32>(0, 4);\n"
        "        KernelBuffer<float32> b = heap KernelBuffer<float32>(0, 4);\n"
        "        M.run<float32>(a, b, 4);\n"
        "        KernelBuffer<int32> c = heap KernelBuffer<int32>(0, 4);\n"
        "        KernelBuffer<int32> d = heap KernelBuffer<int32>(0, 4);\n"
        "        M.run<int32>(c, d, 4);\n"
        "    }\n"
        "}\n";
    Built b = build(src, "cpu");
    if (b.rc == -1) GTEST_SKIP() << "no build/src/cajeta";
    EXPECT_NE(b.rc, 0) << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] scratchK_float32: no cpu device code"), std::string::npos)
        << b.log;
    EXPECT_NE(b.log.find("[xpu-kernel-skipped] scratchK_int32: no cpu device code"), std::string::npos)
        << b.log;
    EXPECT_EQ(b.log.find("[xpu-kernel-skipped] scratchK:"), std::string::npos) << b.log;
}
