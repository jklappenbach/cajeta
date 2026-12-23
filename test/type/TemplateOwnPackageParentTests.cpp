// A parent written bare on a class or interface template names the template's own package's
// type, whatever other type of that short name the instantiating program has loaded.

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <map>
#include <string>

using cajeta_test::CajetaJit;

namespace {

// `zeta` declares a type with the parent's short name; it sorts after `lib` and `test`.
std::map<std::string, std::string> withInterface() {
    std::map<std::string, std::string> s;
    s["lib.Plan"] = "package lib;\npublic interface Plan {\n    int32 base();\n}\n";
    s["lib.Sub"] = "package lib;\npublic interface Sub<E> extends Plan {\n    int32 own();\n}\n";
    s["lib.Impl"] =
        "package lib;\n"
        "public final class Impl<E> implements Sub<E> {\n"
        "    public Impl() { return; }\n"
        "    public int32 base() { return 7; }\n"
        "    public int32 own() { return 9; }\n"
        "}\n";
    s["zeta.Plan"] =
        "package zeta;\n"
        "public class Plan {\n"
        "    public Plan() { return; }\n"
        "    public int32 other() { return 1; }\n"
        "}\n";
    s["test.D"] =
        "package test;\n"
        "import lib.Impl;\n"
        "import lib.Sub;\n"
        "import zeta.Plan;\n"
        "public class D {\n"
        "    public static int32 run() {\n"
        "        Plan z = heap Plan();\n"
        "        Sub<int32> s = heap Impl<int32>();\n"
        "        return s.base() * 10 + s.own() + z.other() * 100;\n"
        "    }\n"
        "}\n";
    return s;
}

std::map<std::string, std::string> withClass() {
    std::map<std::string, std::string> s;
    s["lib.Base"] =
        "package lib;\n"
        "public class Base {\n"
        "    public Base() { return; }\n"
        "    public int32 base() { return 5; }\n"
        "}\n";
    s["lib.Box"] =
        "package lib;\n"
        "public class Box<E> extends Base {\n"
        "    public Box() { return; }\n"
        "    public int32 own() { return 6; }\n"
        "}\n";
    s["zeta.Base"] =
        "package zeta;\n"
        "public class Base {\n"
        "    public Base() { return; }\n"
        "    public int32 other() { return 1; }\n"
        "}\n";
    s["test.E"] =
        "package test;\n"
        "import lib.Box;\n"
        "import zeta.Base;\n"
        "public class E {\n"
        "    public static int32 run() {\n"
        "        Base z = heap Base();\n"
        "        Box<int32> b = heap Box<int32>();\n"
        "        return b.base() * 10 + b.own() + z.other() * 100;\n"
        "    }\n"
        "}\n";
    return s;
}

} // namespace

TEST(TemplateOwnPackageParent, anInterfaceTemplatesBareParentIsItsOwnPackages) {
    auto jit = CajetaJit::compile(withInterface(), "test.D");
    ASSERT_NE(jit, nullptr);
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 179);
}

TEST(TemplateOwnPackageParent, aClassTemplatesBareParentIsItsOwnPackages) {
    auto jit = CajetaJit::compile(withClass(), "test.E");
    ASSERT_NE(jit, nullptr);
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 156);
}
