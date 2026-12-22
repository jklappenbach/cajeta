// A lambda or a piece literal at a pattern's static method (kernel-patterns spec 16.8 to 16.22): the
// class made from it gives the bits of the piece class written by hand, a captured scalar reaches
// the kernel as an argument, and what a piece cannot read is refused by name.
#include "gtest/gtest.h"

#include <string>

#include "../jit/JitTestHelper.h"
#include "cajeta/xpu/XpuTarget.h"

using cajeta_test::CajetaJit;

namespace {

const char* kPatternPre = R"CJ(
package test;
import cajeta.xpu.KernelBuffer;
import cajeta.xpu.KernelStream;
import cajeta.xpu.KernelThread;
@Shape
public interface MapPiece<E> {
    E apply(E v, float32 c);
}
@Shape
public interface FoldPiece<E> {
    E identity();
    E lift(E v, int64 i) { return v; }
    E combine(E a, E b);
    int32 commutative();
}
public final class Square {
    public Square() { return; }
    @Device
    public static float32 apply(float32 v, float32 c) { return v * v; }
}
public final class MapPlan<F, E> {
    F piece;
    public MapPlan(F p) { this.piece #= p; }

    @Kernel
    public static void run(KernelBuffer<E> y, uint32 n, float32 c, F p) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) { y[(int64) i] = (E) p.apply((E) i, c); }
    }

    public #String kernel() { return "" + run.registeredName(); }

    public E at(int32 k, float32 c) {
        KernelBuffer<E> y = heap KernelBuffer<E>((uint64) 8L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [8])(y, (uint32) 8, c, this.piece);
        s.sync();
        E[] got = heap E[8L];
        y.download(got);
        return got[k];
    }
}
public final class Map<piece extends MapPiece<element>, element = float32> {
    public Map() { return; }
    public static #MapPlan<piece, element> of(piece p) { return heap MapPlan<piece, element>(#p); }
    public #MapPlan<piece, element> prepare() { return heap MapPlan<piece, element>(null); }
}
public final class FoldPlan<F, E> {
    public FoldPlan() { return; }

    @Kernel
    public static void run(KernelBuffer<E> y, uint32 n) {
        uint32 i = KernelThread.globalIdX();
        if (i < n) {
            E acc = F.identity();
            uint32 k = 0;
            while (k <= i) { acc = F.combine(acc, F.lift((E) k, (int64) k)); k = k + 1; }
            y[(int64) i] = acc;
        }
    }

    public E at(int32 k) {
        KernelBuffer<E> y = heap KernelBuffer<E>((uint64) 8L);
        KernelStream s #= KernelStream.current();
        run.launch(s, grid: [1], block: [8])(y, (uint32) 8);
        s.sync();
        E[] got = heap E[8L];
        y.download(got);
        return got[k];
    }
}
public final class Fold<piece extends FoldPiece<element>, element = float32> {
    public Fold() { return; }
    public static #FoldPlan<piece, element> of(piece p) { return heap FoldPlan<piece, element>(); }
}
public final class AnyOrder<piece extends FoldPiece<element>, element = float32> {
    public AnyOrder() { return; }
    public static int32 of(piece p) { return piece.commutative(); }
}
)CJ";

int64_t run(const std::string& body) {
    std::string src = std::string(kPatternPre)
        + "public class M {\n    public static int64 run() {\n" + body + "    }\n}\n";
    CajetaJit::Options o;
    o.xpuBackends = {cajeta::xpu::Backend::Cpu};
    auto jit = CajetaJit::compile(src, "test.M", o);
    auto fn = jit->lookup<int64_t (*)()>("run");
    return fn();
}

std::string refusal(const std::string& body) {
    std::string src = std::string(kPatternPre)
        + "public class M {\n    public float32 held;\n    public static int64 run() {\n" + body + "    }\n}\n";
    try {
        CajetaJit::Options o;
        o.xpuBackends = {cajeta::xpu::Backend::Cpu};
        CajetaJit::compile(src, "test.M", o);
    } catch (cajeta::Exception& e) {
        return e.getErrorId() + ": " + e.getMessage();
    }
    return "";
}

// What the build prints for `body`: a kernel the lowering refuses is reported there and left out.
std::string buildLog(const std::string& body) {
    std::string src = std::string(kPatternPre)
        + "public class M {\n    public static int64 run() {\n" + body + "    }\n}\n";
    testing::internal::CaptureStderr();
    try {
        CajetaJit::Options o;
        o.xpuBackends = {cajeta::xpu::Backend::Cpu};
        CajetaJit::compile(src, "test.M", o);
    } catch (cajeta::Exception& e) {
        return testing::internal::GetCapturedStderr() + e.getMessage();
    }
    return testing::internal::GetCapturedStderr();
}

} // namespace

TEST(XpuPiecePattern, aLambdaGivesThePieceClassesValuesOnCpu) {
    EXPECT_EQ(run("        MapPlan<Square, float32> a #= heap Map<Square>().prepare();\n"
                  "        float32 x = a.at(3, 0.0f);\n"
                  "        float32 y = Map.of((v) -> v * v).at(3, 0.0f);\n"
                  "        return (int64) x * 100L + (int64) y;\n"),
              909);
}

TEST(XpuPiecePattern, aLambdaTakesTheShapesOtherParameterOnCpu) {
    EXPECT_EQ(run("        float32 y = Map.of((v, c) -> v * c).at(3, 5.0f);\n        return (int64) y;\n"), 15);
}

TEST(XpuPiecePattern, aCapturedScalarIsAKernelArgumentOnCpu) {
    EXPECT_EQ(run("        int64 sum = 0L;\n"
                  "        int32 k = 1;\n"
                  "        while (k <= 2) {\n"
                  "            float32 a = (float32) k;\n"
                  "            float32 b = 1.0f;\n"
                  "            sum = sum * 100L + (int64) Map.of((v) -> v * a + b).at(3, 0.0f);\n"
                  "            k = k + 1;\n"
                  "        }\n"
                  "        return sum;\n"),
              407);
}

TEST(XpuPiecePattern, aPieceLiteralTakesItsTypesAndDefaultsFromTheShapeOnCpu) {
    EXPECT_EQ(run("        float32 y = Fold.of(piece {\n"
                  "            identity() => 0.0f;\n"
                  "            combine(a, b) => a + b;\n"
                  "        }).at(4);\n"
                  "        float32 z = Fold.of<element: float32>(piece {\n"
                  "            identity() => -1.0f;\n"
                  "            lift(v, int64 i) => v * 2.0f;\n"
                  "            combine(a, b) => a > b ? a : b;\n"
                  "        }).at(4);\n"
                  "        return (int64) y * 100L + (int64) z;\n"),
              1008);
}

// kernel-patterns spec 16.14: the made class is named by its enclosing class, method and ordinal, or by `name:`.
TEST(XpuPiecePattern, aMadePieceIsNamedByItsPlaceOrByNameOnCpu) {
    EXPECT_EQ(run("        String a #= Map.of((v) -> v * v).kernel();\n"
                  "        String b #= Map.of((v) -> v + v).kernel();\n"
                  "        String c #= Map.of(name: \"Cube\", (v) -> v * v * v).kernel();\n"
                  "        int64 got = 0L;\n"
                  "        if (a.contains(\"M_run_piece1\")) { got = got + 1L; }\n"
                  "        if (b.contains(\"M_run_piece2\")) { got = got + 10L; }\n"
                  "        if (c.contains(\"Cube\") && !c.contains(\"piece\")) { got = got + 100L; }\n"
                  "        return got;\n"),
              111);
}

TEST(XpuPiecePattern, twoLiteralsGivenOneNameAreRefused) {
    std::string err = refusal("        float32 x = Map.of(name: \"Twin\", (v) -> v * v).at(3, 0.0f);\n"
                              "        float32 y = Map.of(name: \"Twin\", (v) -> v + v).at(3, 0.0f);\n"
                              "        return (int64) (x + y);\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_LITERAL"), std::string::npos) << err;
    EXPECT_NE(err.find("Twin"), std::string::npos) << err;
}

// kernel-patterns spec 16.25: Fold's kernel does not take its piece, so a literal that captures is refused.
TEST(XpuPiecePattern, aCaptureUnderAKernelThatTakesNoPieceIsRefusedByName) {
    std::string err = buildLog("        float32 gain = 2.0f;\n"
                              "        float32 y = Fold.of(piece {\n"
                              "            identity() => 0.0f;\n"
                              "            lift(v, int64 i) => v * gain;\n"
                              "            combine(a, b) => a + b;\n"
                              "        }).at(4);\n        return (int64) y;\n");
    EXPECT_NE(err.find("gain"), std::string::npos) << err;
    EXPECT_NE(err.find("M_run_piece1"), std::string::npos) << err;
}

// kernel-patterns spec 16.15: a pattern that needs `commutative()` refuses a literal without one, naming the literal's place.
TEST(XpuPiecePattern, aLiteralWithoutAFunctionThePatternNeedsIsRefusedByItsPlace) {
    EXPECT_EQ(run("        return (int64) AnyOrder.of(piece { identity() => 0.0f; combine(a, b) => a + b; commutative() => 1; });\n"), 1);
    std::string err = refusal("        return (int64) AnyOrder.of(piece { identity() => 0.0f; combine(a, b) => a + b; });\n");
    EXPECT_NE(err.find("commutative"), std::string::npos) << err;
    EXPECT_NE(err.find("M_run_piece1"), std::string::npos) << err;
}

TEST(XpuPiecePattern, aLambdaHeldInAVariableIsRefused) {
    std::string err = refusal("        (float32) -> float32 f = (float32 v) -> v * v;\n"
                              "        float32 y = Map.of(f).at(3, 0.0f);\n        return (int64) y;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_LITERAL"), std::string::npos) << err;
}

TEST(XpuPiecePattern, aCapturedBufferIsRefusedByName) {
    std::string err = refusal("        float32[] table = heap float32[4L];\n"
                              "        float32 y = Map.of((v) -> v * table[0]).at(3, 0.0f);\n        return (int64) y;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_CAPTURE"), std::string::npos) << err;
    EXPECT_NE(err.find("table"), std::string::npos) << err;
}

TEST(XpuPiecePattern, aFunctionTheShapeDoesNotNameIsRefused) {
    std::string err = refusal("        float32 y = Fold.of(piece {\n"
                              "            identity() => 0.0f;\n"
                              "            combine(a, b) => a + b;\n"
                              "            finish(a) => a;\n"
                              "        }).at(4);\n        return (int64) y;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_SHAPE"), std::string::npos) << err;
    EXPECT_NE(err.find("finish"), std::string::npos) << err;
    EXPECT_NE(err.find("FoldPiece"), std::string::npos) << err;
}

TEST(XpuPiecePattern, aLambdaWhereThePieceIsSeveralFunctionsIsRefused) {
    std::string err = refusal("        float32 y = Fold.of((a) -> a).at(4);\n        return (int64) y;\n");
    EXPECT_NE(err.find("CAJETA_ERROR_PIECE_SHAPE"), std::string::npos) << err;
    EXPECT_NE(err.find("combine"), std::string::npos) << err;
}
