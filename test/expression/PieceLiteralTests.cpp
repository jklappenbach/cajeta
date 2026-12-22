// A piece literal, `piece { name(params) => expr; ... }` (kernel-patterns spec 16.8): the syntax, and
// that `piece` stays an ordinary name everywhere else.

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

std::string unit(const std::string& body) {
    return "package test;\npublic final class U {\n    public static int32 run() {\n" + body + "    }\n}\n";
}

int32_t run(const std::string& body) {
    auto jit = CajetaJit::compile(unit(body), "test.U");
    auto fn = jit->lookup<int32_t (*)()>("run");
    return fn();
}

std::string refusal(const std::string& body) {
    try {
        CajetaJit::compile(unit(body), "test.U");
    } catch (cajeta::Exception& e) {
        return e.getErrorId() + ": " + e.getMessage();
    }
    return "";
}

}  // namespace

TEST(PieceLiteralTests, pieceStaysAnOrdinaryName) {
    EXPECT_EQ(run("        int32 piece = 3;\n"
                  "        if (piece >= 2) { piece = piece + 1; }\n"
                  "        return piece;\n"),
              4);
}

TEST(PieceLiteralTests, aLiteralOutsideAPatternCallIsRefused) {
    std::string err = refusal("        int32 x = piece { identity() => 0; };\n        return x;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_LITERAL"), std::string::npos) << err;
}

TEST(PieceLiteralTests, anotherLeadingWordIsRefused) {
    std::string err = refusal("        int32 x = part { identity() => 0; };\n        return x;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_LITERAL"), std::string::npos) << err;
    EXPECT_NE(err.find("part"), std::string::npos) << err;
}
