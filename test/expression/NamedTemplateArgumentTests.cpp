// A template argument given by its parameter's name (kernel-patterns spec 16.2 to 16.4): positional
// arguments first, named ones after in any order, gaps filled from defaults, and every spelling
// of the same arguments one type.

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

const char* NT_PRE =
    "package test;\n"
    "public class Five { public static int32 value() { return 5; } }\n"
    "public class Seven { public static int32 value() { return 7; } }\n"
    "public class Nine { public static int32 value() { return 9; } }\n"
    "public class Trio<first, second = Seven, third = Nine> {\n"
    "    public Trio() { return; }\n"
    "    public int32 code() { return first.value() * 100 + second.value() * 10 + third.value(); }\n"
    "}\n"
    "public final class Picker {\n"
    "    public static int32 pick<left, right = Five>() { return left.value() * 10 + right.value(); }\n"
    "}\n";

int32_t run(const std::string& body) {
    std::string src = std::string(NT_PRE)
        + "public final class U {\n    public static int32 run() {\n" + body + "    }\n}\n";
    auto jit = CajetaJit::compile(src, "test.U");
    auto fn = jit->lookup<int32_t (*)()>("run");
    return fn();
}

// The error's id and message for `body`, or "" when it compiled.
std::string refusal(const std::string& body) {
    std::string src = std::string(NT_PRE)
        + "public final class U {\n    public static int32 run() {\n" + body + "    }\n}\n";
    try {
        CajetaJit::compile(src, "test.U");
    } catch (cajeta::Exception& e) {
        return e.getErrorId() + ": " + e.getMessage();
    }
    return "";
}

}  // namespace

TEST(NamedTemplateArgumentTests, namedArgumentsInAnyOrderAreThePositionalType) {
    EXPECT_EQ(run("        Trio<first: Five, second: Nine, third: Seven> a = heap Trio<third: Seven, first: Five, second: Nine>();\n"
                  "        Trio<Five, Nine, Seven> b = a;\n"
                  "        return b.code();\n"),
              597);
}

TEST(NamedTemplateArgumentTests, positionalFirstThenNamed) {
    EXPECT_EQ(run("        Trio<Five, third: Five, second: Nine> a = heap Trio<Five, Nine, Five>();\n"
                  "        return a.code();\n"),
              595);
}

TEST(NamedTemplateArgumentTests, aSkippedParameterTakesItsDefault) {
    EXPECT_EQ(run("        Trio<first: Five, third: Five> a = heap Trio<Five, Seven, Five>();\n"
                  "        Trio<Five, third: Five> b = a;\n"
                  "        return b.code();\n"),
              575);
}

TEST(NamedTemplateArgumentTests, aMethodTemplateTakesNamesAndDefaults) {
    EXPECT_EQ(run("        return Picker.pick<right: Nine, left: Seven>() * 100 + Picker.pick<left: Nine>();\n"), 7995);
    EXPECT_EQ(run("        return Picker.pick<Seven>();\n"), 75);
}

TEST(NamedTemplateArgumentTests, anUnknownNameOnAMethodTemplateIsRefused) {
    std::string err = refusal("        return Picker.pick<left: Nine, middle: Five>();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
    EXPECT_NE(err.find("middle"), std::string::npos) << err;
}

TEST(NamedTemplateArgumentTests, aTernaryBesideALessThanStillParses) {
    EXPECT_EQ(run("        int32 a = 1;\n        int32 b = 2;\n        int32 c = 3;\n"
                  "        return a < b ? c : a;\n"),
              3);
}

TEST(NamedTemplateArgumentTests, anUnknownNameIsRefused) {
    std::string err = refusal("        Trio<first: Five, fourth: Nine> a = heap Trio<Five>();\n        return a.code();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
    EXPECT_NE(err.find("fourth"), std::string::npos) << err;
    EXPECT_NE(err.find("Trio"), std::string::npos) << err;
}

TEST(NamedTemplateArgumentTests, aNameGivenTwiceIsRefused) {
    std::string err = refusal("        Trio<first: Five, first: Nine> a = heap Trio<Five>();\n        return a.code();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
    EXPECT_NE(err.find("first"), std::string::npos) << err;
}

TEST(NamedTemplateArgumentTests, aNameAPositionalArgumentFilledIsRefused) {
    std::string err = refusal("        Trio<Five, first: Nine> a = heap Trio<Five>();\n        return a.code();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
    EXPECT_NE(err.find("first"), std::string::npos) << err;
}

TEST(NamedTemplateArgumentTests, aPositionalArgumentAfterANamedOneIsRefused) {
    std::string err = refusal("        Trio<first: Five, Nine> a = heap Trio<Five>();\n        return a.code();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
}

TEST(NamedTemplateArgumentTests, aSkippedParameterWithNoDefaultIsRefused) {
    std::string err = refusal("        Trio<second: Five> a = heap Trio<Five>();\n        return a.code();\n");
    EXPECT_NE(err.find("CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT"), std::string::npos) << err;
    EXPECT_NE(err.find("first"), std::string::npos) << err;
}
