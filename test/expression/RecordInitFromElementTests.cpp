//
// RecordInitFromElementTests — an aggregate initializer stores the value of an array element, not its
// address. `Point { x: m[0] }` wrote the element's address bits into the field, with no message
// (reported 2026-12-26: x read 8.3e-312 where 1.5 was stored). A field bound to something with no
// value of its type is now refused.
//

#include <gtest/gtest.h>
#include "../jit/JitTestHelper.h"

using cajeta_test::CajetaJit;

TEST(RecordInitFromElementTests, anElementOfAnyTypeIsStoredByValue) {
    const char* src =
        "package test;\n"
        "record Point { float64 x; float64 y; }\n"
        "record Mixed { float64 a; float64 b; int32 n; int64 w; boolean on; float32 f; }\n"
        "record Line { Point head; Point tail; }\n"
        "class Held { int32[] row; public Held() { return; } }\n"
        "class Pair { float64 u; int32 k; public Pair() { return; } }\n"
        "public final class R {\n"
        "    static float64[] shared0;\n"
        "    float64[] own;\n"
        "    public R() { this.own = heap float64[2]; this.own[1] = 9.5; }\n"
        "    static #float64[] made() { float64[] m = heap float64[2]; m[0] = 7.5; return #m; }\n"
        "    Point mine() { return Point { x: this.own[1], y: 0.0 }; }\n"
        "    public static int32 run() {\n"
        "        float64[] m = heap float64[6];\n"
        "        m[0] = 1.5; m[1] = 2.5;\n"
        "        Point p = Point { x: m[0], y: m[1] };\n"
        "        if (p.x != 1.5 || p.y != 2.5) { return 1; }\n"
        "        Point q = Point { m[1], m[0] };\n"
        "        if (q.x != 2.5 || q.y != 1.5) { return 2; }\n"
        "        int32[] is = heap int32[3]; is[2] = -7;\n"
        "        int64[] ls = heap int64[3]; ls[1] = 5000000000L;\n"
        "        boolean[] bs = heap boolean[2]; bs[1] = true;\n"
        "        float32[] fs = heap float32[2]; fs[1] = 0.25f;\n"
        "        int32 i = 1;\n"
        "        Mixed x = Mixed { a: m[i], b: 3.0, n: is[i + 1], w: ls[i], on: bs[i], f: fs[i] };\n"
        "        if (x.a != 2.5 || x.b != 3.0 || x.n != -7 || x.w != 5000000000L || !x.on || x.f != 0.25f) { return 3; }\n"
        "        Mixed wide = Mixed { a: fs[1], b: is[2], n: is[2], w: is[2], on: bs[0], f: fs[1] };\n"
        "        if (wide.a != 0.25 || wide.b != -7.0 || wide.w != -7L || wide.on) { return 4; }\n"
        "        Point[] ps = heap Point[2]; ps[0] = p; ps[1] = q;\n"
        "        Line l = Line { head: ps[1], tail: ps[0] };\n"
        "        if (l.head.x != 2.5 || l.tail.x != 1.5) { return 5; }\n"
        "        int32[][] rows = heap int32[2][]; rows[1] = heap int32[3]; rows[1][2] = 6;\n"
        "        Held h = Held { row: rows[1] };\n"
        "        if (h.row[2] != 6) { return 6; }\n"
        "        Point nested = Point { x: rows[1][2], y: m[0] + m[1] };\n"
        "        if (nested.x != 6.0 || nested.y != 4.0) { return 7; }\n"
        "        float64[] got #= R.made();\n"
        "        Point c = Point { x: got[0], y: 0.0 };\n"
        "        if (c.x != 7.5) { return 8; }\n"
        "        R r = heap R();\n"
        "        Point o = r.mine();\n"
        "        if (o.x != 9.5) { return 9; }\n"
        "        R.shared0 = heap float64[1]; R.shared0[0] = 8.5;\n"
        "        Point s = Point { x: R.shared0[0], y: r.own[1] };\n"
        "        if (s.x != 8.5 || s.y != 9.5) { return 10; }\n"
        "        Pair pr = Pair { u: m[1], k: is[2] };\n"
        "        if (pr.u != 2.5 || pr.k != -7) { return 11; }\n"
        "        return 42;\n"
        "    }\n"
        "}\n";
    auto jit = CajetaJit::compile(src, "test.R");
    auto fn = jit->lookup<int32_t (*)()>("run");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn(), 42);
}
