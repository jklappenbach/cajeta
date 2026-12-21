// A cpu kernel whose work-item loop stays scalar has each item's start marked for the head-zeroing
// pass (kernel-patterns 9f.3.2.1): a register a work item writes only by the byte would otherwise
// chain each item to the one before on an AMD core. A widened loop is left alone, and the switch
// turns the marking off.
#include "XpuCpuBarrierFissionShapes.h"

#include "../PortableEnv.h"   // setenv/unsetenv on MinGW
#include <cstdlib>
#include <string>

using namespace cajeta_fission_shapes;

namespace {

const char* WZ_RUN = "    public static int32 run() { return 1; }\n";

const char* WZ_ELEMENTWISE =
    "    @Kernel\n"
    "    public static void scaleAdd(KernelBuffer<float32> y, KernelBuffer<float32> x, uint32 n) {\n"
    "        uint32 i = KernelThread.globalIdX();\n"
    "        if (i < n) { y[i] = x[i] * 2.0f + 1.0f; }\n"
    "    }\n";

const char* WZ_ROW_MAX =
    "    @Kernel\n"
    "    public static void rowMax(KernelBuffer<float32> y, KernelBuffer<int32> at, KernelBuffer<float32> x, uint32 rows, uint32 cols) {\n"
    "        uint32 r = KernelThread.globalIdX();\n"
    "        if (r < rows) {\n"
    "            float32 best = 0.0f;\n"
    "            int32 pos = 0 - 1;\n"
    "            for (uint32 k = 0; k < cols; k = k + 1) {\n"
    "                float32 v = x[r * cols + k];\n"
    "                if (pos < 0 || v > best) { best = v; pos = (int32) k; }\n"
    "            }\n"
    "            y[r] = best;\n"
    "            at[r] = pos;\n"
    "        }\n"
    "    }\n";

struct WzEnv {
    const char* name;
    WzEnv(const char* n, const char* v) : name(n) { setenv(n, v, 1); }
    ~WzEnv() { unsetenv(name); }
};

#if defined(__x86_64__) || defined(_M_X64)
const bool kX86 = true;
#else
const bool kX86 = false;
#endif

} // namespace

TEST(XpuCpuItemHeadZero, aKernelWithItsOwnLoopIsMarked) {
    WzEnv dbg("CAJETA_XPU_DEBUG_WI_ZERO", "1");
    std::string err = compileCpuCapturingStderr(std::string(PRE) + WZ_ROW_MAX + WZ_RUN + END);
    EXPECT_EQ(err.find("[xpu-cpu-wi-zero] rowMax") != std::string::npos, kX86)
        << "a scalar work-item loop is marked on x86 and nowhere else:\n" << err;
}

TEST(XpuCpuItemHeadZero, aWidenedKernelIsNotMarked) {
    WzEnv dbg("CAJETA_XPU_DEBUG_WI_ZERO", "1");
    std::string err = compileCpuCapturingStderr(std::string(PRE) + WZ_ELEMENTWISE + WZ_RUN + END);
    EXPECT_EQ(err.find("[xpu-cpu-wi-zero]"), std::string::npos)
        << "a straight-line kernel's work-item loop is the vectorizer's; no marker:\n" << err;
}

TEST(XpuCpuItemHeadZero, theSwitchTurnsItOff) {
    WzEnv dbg("CAJETA_XPU_DEBUG_WI_ZERO", "1");
    WzEnv off("CAJETA_XPU_CPU_NO_WI_ZERO", "1");
    std::string err = compileCpuCapturingStderr(std::string(PRE) + WZ_ROW_MAX + WZ_RUN + END);
    EXPECT_EQ(err.find("[xpu-cpu-wi-zero]"), std::string::npos)
        << "CAJETA_XPU_CPU_NO_WI_ZERO leaves every work-item loop unmarked:\n" << err;
}
