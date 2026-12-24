// A template parameter's default written bare names the template's own package's type, whatever
// other type of that short name the instantiating program has loaded.

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <map>
#include <string>

using cajeta_test::CajetaJit;

namespace {

// `zeta` declares a type with the default's short name; it sorts after `lib` and `test`.
std::map<std::string, std::string> sources(const std::string& body) {
    std::map<std::string, std::string> s;
    s["lib.Mark"] =
        "package lib;\n"
        "public final class Mark {\n"
        "    public Mark() { return; }\n"
        "    public static int32 value() { return 7; }\n"
        "}\n";
    s["lib.Box"] =
        "package lib;\n"
        "public final class Box<E, tag = Mark> {\n"
        "    public Box() { return; }\n"
        "    public int32 tagged() { return tag.value(); }\n"
        "}\n";
    s["lib.Pair"] =
        "package lib;\n"
        "public final class Pair<tag = Mark, E = int32> {\n"
        "    public Pair() { return; }\n"
        "    public int32 tagged() { return tag.value(); }\n"
        "}\n";
    s["zeta.Mark"] =
        "package zeta;\n"
        "public final class Mark {\n"
        "    public Mark() { return; }\n"
        "    public static int32 value() { return 1; }\n"
        "}\n";
    s["test.D"] =
        "package test;\n"
        "import lib.Box;\n"
        "import lib.Pair;\n"
        "import zeta.Mark;\n"
        "public class D {\n"
        "    public static int32 run() {\n" + body +
        "    }\n"
        "}\n";
    return s;
}

} // namespace

TEST(TemplateOwnPackageDefault, aTrailingDefaultIsTheTemplatesOwnPackages) {
    auto jit = CajetaJit::compile(sources(
        "        Box<int32> b = heap Box<int32>();\n"
        "        return b.tagged() * 10 + Mark.value();\n"), "test.D");
    ASSERT_NE(jit, nullptr);
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 71);
}

TEST(TemplateOwnPackageDefault, aDefaultSkippedByANamedArgumentIsTheTemplatesOwnPackages) {
    auto jit = CajetaJit::compile(sources(
        "        Pair<E: int64> p = heap Pair<E: int64>();\n"
        "        return p.tagged() * 10 + Mark.value();\n"), "test.D");
    ASSERT_NE(jit, nullptr);
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 71);
}

TEST(TemplateOwnPackageDefault, anArgumentGivenStillWins) {
    auto jit = CajetaJit::compile(sources(
        "        Box<int32, Mark> b = heap Box<int32, Mark>();\n"
        "        return b.tagged() * 10 + Mark.value();\n"), "test.D");
    ASSERT_NE(jit, nullptr);
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 11);
}
