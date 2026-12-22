// `typeof(T.method())` names the type a static no-argument method of `T` returns, so a template reads
// a type from its argument (kernel-patterns spec 16.6: a pattern's accumulator is what its piece's
// `identity()` returns).

#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

const char* TO_PRE =
    "package test;\n"
    "public class IntPiece { public static int64 identity() { return 5000000000L; } }\n"
    "public class FloatPiece { public static float32 identity() { return 1.5f; } }\n"
    "public class NoPiece { public static int32 other() { return 1; } }\n"
    "public class Holder<A> {\n"
    "    public A v;\n"
    "    public Holder(A x) { this.v = x; }\n"
    "    public A get() { return this.v; }\n"
    "}\n"
    "public class Reader<R> {\n"
    "    public Reader() { return; }\n"
    "    public typeof(R.identity()) start() { return R.identity(); }\n"
    "    public #Holder<typeof(R.identity())> held() { return heap Holder<typeof(R.identity())>(R.identity()); }\n"
    "    public typeof(R.identity()) last(int64 n) {\n"
    "        typeof(R.identity())[] all = heap typeof(R.identity())[n];\n"
    "        for (int64 i = 0L; i < n; i = i + 1L) { all[i] = R.identity(); }\n"
    "        return all[n - 1L];\n"
    "    }\n"
    "}\n";

int64_t run(const std::string& body) {
    std::string src = std::string(TO_PRE)
        + "public final class U {\n    public static int64 run() {\n" + body + "    }\n}\n";
    auto jit = CajetaJit::compile(src, "test.U");
    auto fn = jit->lookup<int64_t (*)()>("run");
    return fn();
}

std::string refusal(const std::string& body) {
    std::string src = std::string(TO_PRE)
        + "public final class U {\n    public static int64 run() {\n" + body + "    }\n}\n";
    try {
        CajetaJit::compile(src, "test.U");
    } catch (cajeta::Exception& e) {
        return e.getErrorId() + ": " + e.getMessage();
    }
    return "";
}

}  // namespace

TEST(TypeofResultTypeTests, aTemplateReadsItsArgumentsResultType) {
    EXPECT_EQ(run("        Reader<IntPiece> a = heap Reader<IntPiece>();\n"
                  "        int64 x = a.start();\n"
                  "        Holder<int64> h #= a.held();\n"
                  "        return x + h.get();\n"),
              10000000000LL);
}

TEST(TypeofResultTypeTests, eachArgumentGivesItsOwnType) {
    EXPECT_EQ(run("        Reader<FloatPiece> a = heap Reader<FloatPiece>();\n"
                  "        Holder<float32> h #= a.held();\n"
                  "        float32 x = a.start() + h.get();\n"
                  "        return (int64) (x * 10.0f);\n"),
              30);
}

TEST(TypeofResultTypeTests, aLocalTakesTheType) {
    EXPECT_EQ(run("        typeof(IntPiece.identity()) v = IntPiece.identity();\n"
                  "        return v + 1L;\n"),
              5000000001LL);
}

// kernel-patterns plan 9a.2.2.4.10: an array of a typeof type, declared and created.
TEST(TypeofResultTypeTests, anArrayOfTheTypeIsDeclaredAndCreated) {
    EXPECT_EQ(run("        typeof(IntPiece.identity())[] a = heap typeof(IntPiece.identity())[3L];\n"
                  "        a[0] = 3L;\n"
                  "        a[2] = IntPiece.identity();\n"
                  "        return a[2] + a[0];\n"),
              5000000003LL);
}

TEST(TypeofResultTypeTests, aTemplateMakesAnArrayOfItsArgumentsResultType) {
    EXPECT_EQ(run("        Reader<IntPiece> a = heap Reader<IntPiece>();\n"
                  "        Reader<FloatPiece> b = heap Reader<FloatPiece>();\n"
                  "        return a.last(4L) + (int64) (b.last(2L) * 10.0f);\n"),
              5000000015LL);
}

TEST(TypeofResultTypeTests, aMissingMethodIsRefusedNamingBoth) {
    std::string err = refusal("        Reader<NoPiece> a = heap Reader<NoPiece>();\n        return 0L;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_TYPEOF"), std::string::npos) << err;
    EXPECT_NE(err.find("NoPiece"), std::string::npos) << err;
    EXPECT_NE(err.find("identity"), std::string::npos) << err;
}

TEST(TypeofResultTypeTests, aPrimitiveArgumentIsRefused) {
    std::string err = refusal("        Reader<int32> a = heap Reader<int32>();\n        return 0L;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_TYPEOF"), std::string::npos) << err;
    EXPECT_NE(err.find("int32"), std::string::npos) << err;
}
