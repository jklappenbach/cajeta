// Among overloads of one name and arity with no exact match, a positional call does not take one
// that would pass an integer as a float (or a float as an integer) while another would not. Before,
// every positional candidate tied and the first by signature was taken, so `swap(anInt64, 16)`
// called `swap(float32, uint32)` (kernel-patterns plan 9a.2.2.5). Candidates that differ only by
// integer width keep the first by signature: `Bits.count` of an int64 is the 32-bit count.

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

int32_t run(const std::string& decls, const std::string& body) {
    std::string src = "package test;\npublic final class D {\n" + decls +
                      "    public static int32 run() {\n" + body + "    }\n}\n";
    auto jit = CajetaJit::compile(src, "test.D");
    if (!jit) return -999;
    auto f = jit->lookup<int32_t (*)()>("run");
    return f ? f() : -998;
}

const char* kSwap =
    "    static int64 swap(float32 v, uint32 m) { return 100L + (int64) v + (int64) m; }\n"
    "    static int64 swap(int64 v, uint32 m) { return 200L + v + (int64) m; }\n";
const char* kSwapFlipped =
    "    static int64 swap(int64 v, uint32 m) { return 200L + v + (int64) m; }\n"
    "    static int64 swap(float32 v, uint32 m) { return 100L + (int64) v + (int64) m; }\n";
const char* kWiden =
    "    static int64 wide(float64 v) { return 100L + (int64) v; }\n"
    "    static int64 wide(int64 v) { return 200L + v; }\n";

} // namespace

TEST(PositionalOverloadRanking, theExactlyTypedArgumentPicksItsOverload) {
    EXPECT_EQ(run(kSwap, "        int64 a = 5L;\n        return (int32) D.swap(a, 16);\n"), 221);
    EXPECT_EQ(run(kSwap, "        float32 a = 5.0f;\n        return (int32) D.swap(a, 16);\n"), 121);
}

TEST(PositionalOverloadRanking, declarationOrderDoesNotDecide) {
    EXPECT_EQ(run(kSwapFlipped, "        int64 a = 5L;\n        return (int32) D.swap(a, 16);\n"), 221);
    EXPECT_EQ(run(kSwapFlipped, "        float32 a = 5.0f;\n        return (int32) D.swap(a, 16);\n"), 121);
}

TEST(PositionalOverloadRanking, anIntegerStaysAnIntegerWhenItCan) {
    EXPECT_EQ(run(kWiden, "        int32 a = 7;\n        return (int32) D.wide(a);\n"), 207);
    EXPECT_EQ(run(kWiden, "        float32 a = 7.0f;\n        return (int32) D.wide(a);\n"), 107);
}

TEST(PositionalOverloadRanking, integerWidthsKeepTheFirstBySignature) {
    const char* kWidth =
        "    static int64 bits(uint32 v) { return 32L; }\n"
        "    static int64 bits(uint64 v) { return 64L; }\n";
    EXPECT_EQ(run(kWidth, "        int64 a = 5L;\n        return (int32) D.bits(a);\n"), 32);
    EXPECT_EQ(run(kWidth, "        uint64 a = (uint64) 5L;\n        return (int32) D.bits(a);\n"), 64);
}

TEST(PositionalOverloadRanking, anExactMatchIsStillTaken) {
    EXPECT_EQ(run(kSwap, "        int64 a = 5L;\n        return (int32) D.swap(a, (uint32) 16);\n"), 221);
    EXPECT_EQ(run(kWiden, "        float64 a = 7.0;\n        return (int32) D.wide(a);\n"), 107);
}
