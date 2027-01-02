// ptxas holds a kernel that states `.maxntid` to a register tier that keeps
// blocks resident, and spills a word rather than pass it (kernel-patterns
// 18.1.2, measured on sm_89 with ptxas 13.3: 80 registers at 256 threads, 128
// at 128). These pin when the compiler asks again with a `.maxnreg`, and when
// it leaves the kernel alone.
#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "cajeta/xpu/nvidia/NvptxBackend.h"

using namespace cajeta::xpu::nvidia;

namespace {
    const char* kPtx =
        ".version 7.8\n.target sm_89\n.address_size 64\n\n"
        ".visible .entry k(\n\t.param .u64 k_param_0\n)\n"
        ".maxntid 256\n{\n\tret;\n}\n";

    PtxasKernelStats spilling(unsigned registers, unsigned stack, unsigned stores) {
        PtxasKernelStats st;
        st.name = "k";
        st.registers = registers;
        st.stackBytes = stack;
        st.spillStoreBytes = stores;
        st.spillLoadBytes = 4;
        return st;
    }
}

TEST(NvptxMaxnregRetryTests, aSmallSpillUnderAStatedMaxntidAsksAgain) {
    auto r = occupancyCapRetryBase(kPtx, spilling(80, 8, 12));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, 80u);
}

TEST(NvptxMaxnregRetryTests, noSpillIsLeftAlone) {
    EXPECT_FALSE(occupancyCapRetryBase(kPtx, spilling(80, 0, 0)).has_value());
}

// A frame with no spill stores is a construct legalized through memory: more
// registers do not move it.
TEST(NvptxMaxnregRetryTests, aFrameWithNoSpillStoresIsLeftAlone) {
    EXPECT_FALSE(occupancyCapRetryBase(kPtx, spilling(48, 32, 0)).has_value());
}

// A large frame is real pressure or a software tile, not the cap's one word.
TEST(NvptxMaxnregRetryTests, aLargeFrameIsLeftAlone) {
    EXPECT_FALSE(occupancyCapRetryBase(kPtx, spilling(64, 64, 356)).has_value());
}

TEST(NvptxMaxnregRetryTests, aKernelWithNoMaxntidIsLeftAlone) {
    std::string ptx = kPtx;
    ptx.erase(ptx.find(".maxntid 256\n"), std::strlen(".maxntid 256\n"));
    EXPECT_FALSE(occupancyCapRetryBase(ptx, spilling(80, 8, 12)).has_value());
}

// The author's own register bound is the author's decision.
TEST(NvptxMaxnregRetryTests, aStatedMaxnregIsLeftAlone) {
    std::string ptx = kPtx;
    ptx.insert(ptx.find("{\n"), ".maxnreg 80\n");
    EXPECT_FALSE(occupancyCapRetryBase(ptx, spilling(80, 8, 12)).has_value());
}

// ptxas has no more to give at the architectural ceiling.
TEST(NvptxMaxnregRetryTests, aKernelAtTheRegisterCeilingIsLeftAlone) {
    EXPECT_FALSE(occupancyCapRetryBase(kPtx, spilling(255, 8, 12)).has_value());
}

// A stated .minnctapersm (@Occupancy minResident) fixes the registers: two
// blocks of 256 threads leave 128, and ptxas holds prefillTile128Split and
// DenseSlice128 there whatever .maxnreg says (measured 2027-01-02). Asking
// again is three wasted assemblies.
TEST(NvptxMaxnregRetryTests, aKernelAtItsStatedResidencyTierIsLeftAlone) {
    std::string ptx = kPtx;
    ptx.insert(ptx.find("{\n"), ".minnctapersm 2\n");
    EXPECT_FALSE(occupancyCapRetryBase(ptx, spilling(128, 16, 12)).has_value());
    EXPECT_EQ(occupancyHardTier(256, 2), 128u);
    EXPECT_EQ(occupancyHardTier(128, 2), 255u);
    EXPECT_EQ(occupancyHardTier(256, 0), 255u);
    EXPECT_EQ(occupancyHardTier(0, 2), 255u);
    EXPECT_EQ(occupancyHardTier(512, 0), 128u);
    EXPECT_EQ(occupancyHardTier(1024, 0), 64u);
}

// Below that tier it still asks.
TEST(NvptxMaxnregRetryTests, aKernelBelowItsStatedResidencyTierAsksAgain) {
    std::string ptx = kPtx;
    ptx.insert(ptx.find("{\n"), ".minnctapersm 2\n");
    auto r = occupancyCapRetryBase(ptx, spilling(64, 16, 24));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, 64u);
}

// One full block must fit the SM's registers, stated residency or not: the
// gemm256 kernels sit at 128 registers under .maxntid 512, and at .maxnreg 136
// they assemble spill-free and then fail every launch of a 512-thread block
// (CUDA 701, measured on the RTX 4090 2027-01-02). They are left spilling.
TEST(NvptxMaxnregRetryTests, aKernelWhoseFullBlockFillsTheRegisterFileIsLeftAlone) {
    std::string ptx = kPtx;
    const std::string from = ".maxntid 256";
    ptx.replace(ptx.find(from), from.size(), ".maxntid 512");
    EXPECT_FALSE(occupancyCapRetryBase(ptx, spilling(128, 8, 4)).has_value());
    // Below it the kernel still asks.
    EXPECT_TRUE(occupancyCapRetryBase(ptx, spilling(112, 8, 4)).has_value());
}

// At 256 threads one block leaves 256 registers: 128 asks.
TEST(NvptxMaxnregRetryTests, withNoStatedResidencyThereIsNoTier) {
    EXPECT_TRUE(occupancyCapRetryBase(kPtx, spilling(128, 8, 4)).has_value());
}

TEST(NvptxMaxnregRetryTests, withMaxnregStatesTheBoundAfterMaxntid) {
    std::string out = withMaxnreg(kPtx, 88);
    EXPECT_NE(out.find(".maxntid 256\n.maxnreg 88\n{"), std::string::npos) << out;
    // Once, and nothing else moved.
    EXPECT_EQ(out.size(), std::strlen(kPtx) + std::strlen(".maxnreg 88\n"));
}

TEST(NvptxMaxnregRetryTests, withMaxnregLeavesPtxWithoutMaxntidUnchanged) {
    std::string ptx = kPtx;
    ptx.erase(ptx.find(".maxntid 256\n"), std::strlen(".maxntid 256\n"));
    EXPECT_EQ(withMaxnreg(ptx, 88), ptx);
}
