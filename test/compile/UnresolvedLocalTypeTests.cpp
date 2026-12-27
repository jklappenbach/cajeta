//
// Regression: an explicit local-variable type that fails to resolve must be a
// CLEAN diagnostic (CAJETA_ERROR_UNRESOLVED_TYPE), never a SIGSEGV. A null type
// used to flow straight into LocalVariableDeclaration::generateCode and crash at
// the first deref (type->hasValueSemantics()). This guards the fail-loud check
// added in CajetaLlvmVisitor::visitLocalVariableDeclaration. The historical
// trigger was a renamed class (the old Buffer name -> KernelBuffer) still spelled the
// old way in a declaration — see MatrixTests / VectorTypeTests.
//

#include <gtest/gtest.h>
#include "../jit/JitTestHelper.h"
#include "../../src/cajeta/error/Exception.h"

#include <string>

using cajeta_test::CajetaJit;

// A local declared at a type name that resolves to nothing throws, not crashes.
TEST(UnresolvedLocalTypeTests, unknownExplicitTypeFailsLoud) {
    std::string src = std::string("package test;\n") +
        "public final class D {\n"
        "    public static int32 run() {\n"
        "        NoSuchType x = heap NoSuchType(0, 5);\n"
        "        return 0;\n"
        "    }\n"
        "}\n";
    try {
        CajetaJit::compile(src, "test.D");
        FAIL() << "expected CAJETA_ERROR_UNRESOLVED_TYPE";
    } catch (cajeta::Exception& e) {
        EXPECT_EQ(e.getErrorId(), "CAJETA_ERROR_UNRESOLVED_TYPE");
    }
}

// The stale-rename shape specifically: a parameterized unknown type (the
// renamed class still spelled the old parameterized way) is the same clean
// error, not a crash. Uses an unambiguously nonexistent name so the result
// doesn't depend on which stdlib packages happen to be loaded.
TEST(UnresolvedLocalTypeTests, unknownParameterizedTypeFailsLoud) {
    std::string src = std::string("package test;\n") +
        "public final class D {\n"
        "    public static int32 run() {\n"
        "        NoSuchBuffer<int32> b = heap NoSuchBuffer<int32>(0, 5);\n"
        "        return 0;\n"
        "    }\n"
        "}\n";
    try {
        CajetaJit::compile(src, "test.D");
        FAIL() << "expected CAJETA_ERROR_UNRESOLVED_TYPE";
    } catch (cajeta::Exception& e) {
        EXPECT_EQ(e.getErrorId(), "CAJETA_ERROR_UNRESOLVED_TYPE");
    }
}

namespace {

// Compiles `body` as the body of test.D.run, beside a method that takes a lambda and a class declared after it.
std::string errorOf(const std::string& body) {
    std::string src = std::string("package test;\n") +
        "public final class D {\n"
        "    static void each(() -> void b) { b(); }\n"
        "    public static int32 run() {\n" + body + "\n        return 0;\n    }\n}\n"
        "class Later { public int32 n; public Later() { this.n = 3; } }\n";
    try {
        CajetaJit::compile(src, "test.D");
    } catch (cajeta::Exception& e) {
        return e.getErrorId();
    }
    return "";
}

} // namespace

// Locals below the top level of a method are built by a path of their own, which let an unknown type
// through to a crash in codegen (reported 2026-12-26 from a cajeta-unit test lambda).
TEST(UnresolvedLocalTypeTests, unknownTypeInANestedBlockFailsLoud) {
    const std::string decl = "NoSuchType m = heap NoSuchType();";
    const std::string bodies[] = {
        "if (1 > 0) { " + decl + " }",
        "while (false) { " + decl + " }",
        "for (int32 i = 0; i < 1; i = i + 1) { " + decl + " }",
        "for (NoSuchType i = null; false; ) { }",
        "switch (1) { case 1: { " + decl + " } default: { } }",
        "try { " + decl + " } catch (cajeta.error.Exception e) { }",
        "scope { " + decl + " }",
        "{ " + decl + " }",
        "if (1 > 0) { NoSuchType[] m = null; }",
    };
    for (const auto& b : bodies)
        EXPECT_EQ(errorOf(b), "CAJETA_ERROR_UNRESOLVED_TYPE") << b;
}

TEST(UnresolvedLocalTypeTests, unknownTypeInALambdaBodyFailsLoud) {
    const std::string bodies[] = {
        "D.each(() -> { NoSuchType m = heap NoSuchType(); });",
        "D.each(() -> { NoSuchType m #= NoSuchType.make(\"x\"); });",
        "D.each(() -> { if (1 > 0) { NoSuchType m = null; } });",
    };
    for (const auto& b : bodies)
        EXPECT_EQ(errorOf(b), "CAJETA_ERROR_UNRESOLVED_TYPE") << b;
}

// An unknown element type dropped the whole loop and compiled.
TEST(UnresolvedLocalTypeTests, unknownForEachElementTypeFailsLoud) {
    EXPECT_EQ(errorOf("int32[] a = heap int32[2]; for (NoSuchType x : a) { }"),
              "CAJETA_ERROR_UNRESOLVED_TYPE");
}

// These compiled, and the unknown name was lost: the allocation made nothing and the test was false.
TEST(UnresolvedLocalTypeTests, unknownTypeInAnExpressionFailsLoud) {
    const std::string bodies[] = {
        "Object o = null; Object p = (NoSuchType) o;",
        "Object o = null; if (o instanceof NoSuchType) { }",
        "Object o = null; if (o instanceof NoSuchType m) { }",
        "Object o = heap NoSuchType();",
        "Object o = heap no.such.NoSuchType();",
        "heap NoSuchType();",
        "Object o = heap NoSuchType[3];",
    };
    for (const auto& b : bodies)
        EXPECT_EQ(errorOf(b), "CAJETA_ERROR_UNRESOLVED_TYPE") << b;
}

// A class declared later in the file, and a type parameter, still resolve in nested blocks.
TEST(UnresolvedLocalTypeTests, knownTypesInNestedBlocksStillCompile) {
    std::string src = std::string("package test;\n") +
        "public final class D {\n"
        "    static void each(() -> void b) { b(); }\n"
        "    static E first<E>(E a, E b) { if (1 > 0) { E t = a; return t; } return b; }\n"
        "    public static int32 run() {\n"
        "        int32 sum = D.first<int32>(4, 5) + heap Box<int32>(6).twice();\n"
        "        if (sum > 0) { Later m = heap Later(); sum = sum + m.n; }\n"
        "        for (Later m = heap Later(); m.n > 3; ) { }\n"
        "        D.each(() -> { Later m = heap Later(); int32 k = m.n; });\n"
        "        Object o = heap Later();\n"
        "        if (o instanceof Later m) { Later p = (Later) o; sum = sum + p.n; }\n"
        "        return sum;\n"
        "    }\n}\n"
        "class Later { public int32 n; public Later() { this.n = 3; } }\n"
        "class Box<T> { T v; public Box(T v) { this.v = v; }\n"
        "    public T twice() { while (true) { T t = this.v; return t; } return this.v; } }\n";
    auto jit = CajetaJit::compile(src, "test.D");
    auto run = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(run(), 16);
}

// open-defects D-28: a package on the classpath without the one it depends on.
TEST(UnresolvedLocalTypeTests, anImportThatNothingHoldsIsNamed) {
    std::string src =
        "package test;\n"
        "import dev.nowhere.kernels.Gone;\n"
        "public final class D {\n"
        "    public static int32 run() { Gone.into(3); return 0; }\n"
        "}\n";
    try {
        CajetaJit::compile(src, "test.D");
        FAIL() << "expected CAJETA_ERROR_UNRESOLVED_TYPE";
    } catch (cajeta::Exception& e) {
        EXPECT_EQ(e.getErrorId(), "CAJETA_ERROR_UNRESOLVED_TYPE");
        EXPECT_NE(e.getMessage().find("imported as dev.nowhere.kernels.Gone"), std::string::npos) << e.getMessage();
    }
}
