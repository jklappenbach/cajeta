// A plain formal joins the drop chain only when the caller handed over a title: a call that lends its arguments pays one test, not two runtime calls a formal.
#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <string>

using cajeta_test::CajetaJit;

namespace {

const char* kCell =
    "package test;\n"
    "public final class Cell {\n"
    "    public int32 n;\n"
    "    public Cell(int32 v) { this.n = v; }\n"
    "}\n";

std::unique_ptr<CajetaJit> build(const std::string& body) {
    CajetaJit::Options opts;
    opts.captureIr = true;
    return CajetaJit::compile(std::string(kCell)
        + "public final class D {\n" + body
        + "    public static int32 run() {\n"
          "        int64 base = Cajeta.liveCount();\n"
          "        int32 t = D.work();\n"
          "        return (int32) (Cajeta.liveCount() - base) * 1000 + t;\n"
          "    }\n"
          "}\n", "test.D", opts);
}

int32_t run(const std::string& body) { return build(body)->lookup<int32_t (*)()>("run")(); }

/** The IR of the first function whose symbol contains `name`. */
std::string functionIr(const std::string& ir, const std::string& name) {
    size_t at = 0;
    while ((at = ir.find("\ndefine ", at)) != std::string::npos) {
        size_t eol = ir.find('\n', at + 1);
        if (ir.substr(at, eol - at).find(name) != std::string::npos) return ir.substr(at, ir.find("\n}", at) - at);
        at = eol;
    }
    return "";
}

/** The label of the block that holds the first occurrence of `what`, "" when it is in the entry block. */
std::string blockOf(const std::string& fn, const std::string& what) {
    size_t at = fn.find(what);
    if (at == std::string::npos) return "<absent>";
    std::string label;
    size_t line = 0;
    while (line < at) {
        size_t eol = fn.find('\n', line);
        std::string s = fn.substr(line, eol - line);
        if (!s.empty() && s[0] != ' ' && s.find("define") == std::string::npos && s.find(':') != std::string::npos) label = s.substr(0, s.find(':'));
        line = eol + 1;
    }
    return label;
}

const char* kPeek =
    "    static int32 peek(Cell a, Cell b, String s) { return a.n + b.n + (int32) s.size(); }\n";

}  // namespace

TEST(FormalDropEntryTests, lentFormalsSkipTheChain) {
    auto jit = build(std::string(kPeek)
        + "    static int32 work() { Cell a = heap Cell(3); Cell b = heap Cell(4); return D.peek(a, b, \"xy\"); }\n");
    std::string fn = functionIr(jit->getModuleIr(), "peek");
    ASSERT_FALSE(fn.empty());
    EXPECT_NE(blockOf(fn, "@__cajeta_drop_push_flag").find("formal_owned"), std::string::npos) << fn;
    EXPECT_NE(blockOf(fn, "@__cajeta_drop_pop_run").find("formal_drop"), std::string::npos) << fn;
    EXPECT_EQ(jit->lookup<int32_t (*)()>("run")(), 9);
}

TEST(FormalDropEntryTests, aTransferredFormalIsDroppedOnce) {
    EXPECT_EQ(run(std::string(kPeek)
        + "    static int32 work() { Cell a = heap Cell(3); Cell b = heap Cell(4); return D.peek(#a, b, \"xy\") + D.peek(#heap Cell(1), #b, \"z\"); }\n"), 15);
}

TEST(FormalDropEntryTests, aFormalMovedOutIsNotDroppedAgain) {
    const std::string keep =
        "    Cell held;\n"
        "    public D() { this.held = null; }\n"
        "    void keep(Cell a) { this.held #= a; }\n";
    EXPECT_EQ(run(keep + "    static int32 work() { D d = heap D(); d.keep(#heap Cell(5)); return d.held.n; }\n"), 5);
    EXPECT_EQ(run(keep + "    static int32 work() { Cell c = heap Cell(6); D d = heap D(); d.keep(c); return d.held.n; }\n"), 6);
}

TEST(FormalDropEntryTests, aReassignedFormalKeepsItsEntry) {
    const std::string swap =
        "    static int32 swap(Cell a, Cell b) { if (a.n > 0) { a #= heap Cell(b.n + 10); } return a.n; }\n";
    auto jit = build(swap + "    static int32 work() { Cell a = heap Cell(3); Cell b = heap Cell(4); return D.swap(a, b); }\n");
    EXPECT_EQ(blockOf(functionIr(jit->getModuleIr(), "swap"), "@__cajeta_drop_push_flag").find("formal_owned"), std::string::npos);
    EXPECT_EQ(jit->lookup<int32_t (*)()>("run")(), 14);
    EXPECT_EQ(run(swap + "    static int32 work() { return D.swap(#heap Cell(3), #heap Cell(4)); }\n"), 14);
}

TEST(FormalDropEntryTests, everyWayOutPopsWhatWasPushed) {
    const std::string ways =
        "    static int32 ways(Cell a, Cell b, int32 k) {\n"
        "        int32 i = 0;\n"
        "        while (i < 4) {\n"
        "            Cell t = heap Cell(i);\n"
        "            if (k == 1 && i == 2) { return a.n + t.n; }\n"
        "            if (k == 2 && i == 1) { break; }\n"
        "            i = i + 1;\n"
        "        }\n"
        "        if (k == 3) { throw heap Exception(\"k\"); }\n"
        "        return b.n + i;\n"
        "    }\n"
        "    static int32 caught(int32 k, boolean give) {\n"
        "        try {\n"
        "            if (give) { return D.ways(#heap Cell(10), #heap Cell(20), k); }\n"
        "            Cell a = heap Cell(10);\n"
        "            Cell b = heap Cell(20);\n"
        "            return D.ways(a, b, k);\n"
        "        } catch (Exception e) { return 7; }\n"
        "    }\n";
    EXPECT_EQ(run(ways + "    static int32 work() { return D.caught(0, true) + D.caught(1, true) + D.caught(2, true); }\n"), 24 + 12 + 21);
    EXPECT_EQ(run(ways + "    static int32 work() { return D.caught(0, false) + D.caught(1, false) + D.caught(2, false); }\n"), 24 + 12 + 21);
    EXPECT_EQ(run(ways + "    static int32 work() { D.caught(3, true); D.caught(3, false); return D.caught(0, true); }\n") % 1000, 24);
}
