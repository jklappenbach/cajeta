//
// kernel-patterns plan 10.2.1.5.10: a type argument that names no type is a
// located CAJETA_ERROR_UNRESOLVED_TYPE naming the argument. It used to leave
// the compiler as a bare string throw and abort the process.
//

#include <gtest/gtest.h>
#include "../jit/JitTestHelper.h"
#include "../../src/cajeta/error/Exception.h"

#include <string>

using cajeta_test::CajetaJit;

namespace {

// Compiles `src` and returns the error's id, line and message, or "" when it compiled.
std::string compileError(const std::string& src) {
    try {
        CajetaJit::compile(src, "test.D");
    } catch (cajeta::Exception& e) {
        return e.getErrorId() + " @" + std::to_string(e.getLine()) + ": " + e.getMessage();
    }
    return "";
}

const char* kBox =
    "package test;\n"
    "public final class Box<A, B = A> {\n"
    "    public Box() { return; }\n"
    "    public int32 one() { return 1; }\n"
    "}\n";

}  // namespace

TEST(UnresolvedTemplateArgumentTests, anUnknownArgumentOfALocalNamesTheArgument) {
    std::string err = compileError(std::string(kBox) +
        "public final class D {\n"
        "    public static int32 run() {\n"
        "        Box<Gone, D> b = heap Box<Gone, D>();\n"
        "        return b.one();\n"
        "    }\n"
        "}\n");
    EXPECT_NE(err.find("CAJETA_ERROR_UNRESOLVED_TYPE"), std::string::npos) << err;
    EXPECT_NE(err.find("Gone"), std::string::npos) << err;
    EXPECT_NE(err.find("@8:"), std::string::npos) << err;
}

TEST(UnresolvedTemplateArgumentTests, anUnknownArgumentOfACreatorNamesTheArgument) {
    std::string err = compileError(std::string(kBox) +
        "public final class D {\n"
        "    public static int32 run() {\n"
        "        return heap Box<D, Gone>().one();\n"
        "    }\n"
        "}\n");
    EXPECT_NE(err.find("CAJETA_ERROR_UNRESOLVED_TYPE"), std::string::npos) << err;
    EXPECT_NE(err.find("Gone"), std::string::npos) << err;
}

TEST(UnresolvedTemplateArgumentTests, knownArgumentsStillCompile) {
    std::string err = compileError(std::string(kBox) +
        "public final class D {\n"
        "    public static int32 run() {\n"
        "        Box<D, D> b = heap Box<D, D>();\n"
        "        return b.one();\n"
        "    }\n"
        "}\n");
    EXPECT_EQ(err, "");
}
