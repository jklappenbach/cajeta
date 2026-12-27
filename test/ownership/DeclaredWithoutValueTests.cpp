//
// DeclaredWithoutValueTests — a local declared without a value owns nothing until it is assigned. Its
// drop entry used to hold whatever the stack slot held: the first assignment freed that, and in a loop
// it freed the previous pass's value again (open-defects D-27; cajeta-docs' fuzz test crashed on it).
// The allocator hands a freed address to the next request of its size, so each loop makes a second value
// after the assignment: when the first was freed, both are at one address and the second overwrites it.
// The program is a real executable at -O0, for an optimizer folds the read of the unset slot away.
//

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include "../PortableEnv.h"

namespace fs = std::filesystem;

namespace {

std::string compilerBinary() {
    const char* envRoot = std::getenv("CAJETA_SOURCE_ROOT");
#ifdef CAJETA_SOURCE_ROOT_DEFAULT
    std::string r = envRoot && *envRoot ? envRoot : CAJETA_SOURCE_ROOT_DEFAULT;
#else
    std::string r = envRoot && *envRoot ? envRoot : ".";
#endif
    return r + "/build/src/cajeta";
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

const char* kProgram = R"CJ(package test;
public class Cell { public int64 v; public Cell(int64 v) { this.v = v; } }
public final class D {
    static int32 pick(int64 i) { return (int32) (i % 3L); }
    // Leaves non-zero words where the next call's locals will be.
    static int64 dirty(int64 a) {
        int64 b = a * 3L; int64 c = b + 7L; int64 d = c * 5L; int64 e = d + a; int64 f = e * 3L; int64 g = f + b;
        return b + c + d + e + f + g;
    }
    static int64 arrays() {
        int64 i = 0; int64 sum = 0;
        while (i < 300) {
            int8[] buf;
            int32 m = D.pick(i);
            if (m == 0) { buf = heap int8[40L]; buf[0] = (int8) 1; }
            else if (m == 1) { buf = heap int8[40L]; buf[0] = (int8) 2; }
            else { buf = heap int8[40L]; buf[0] = (int8) 3; }
            int8[] other = heap int8[buf.count()]; other[0] = (int8) 50;
            sum = sum + (int64) buf[0];
            i = i + 1;
        }
        return sum;
    }
    static int64 classes() {
        int64 i = 0; int64 sum = 0;
        while (i < 300) {
            Cell c;
            if (D.pick(i) == 0) { c = heap Cell(1L); } else { c = heap Cell(2L); }
            Cell other = heap Cell(50L);
            sum = sum + c.v;
            i = i + 1;
        }
        return sum;
    }
    static int64 strings() {
        int64 i = 0; int64 sum = 0;
        while (i < 300) {
            String s;
            if (D.pick(i) == 0) { s = "a longer piece of text than fits inline, number " + i; } else { s = "another piece of text that is long, number " + i; }
            String other = "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ, number " + i;
            if (s.charAt(0) == (int8) 90) { return -1L; }
            sum = sum + s.count();
            i = i + 1;
        }
        return sum;
    }
    static int64 never(int64 i) {
        int8[] buf; Cell c; String s;
        if (i < 0L) { buf = heap int8[4]; c = heap Cell(1L); s = "x" + i; return buf.count() + c.v + s.count(); }
        return i;
    }
    public static int64 runArrays() { D.dirty(12345678901L); return D.arrays(); }
    public static int64 runClasses() { D.dirty(12345678901L); return D.classes(); }
    public static int64 runStrings() { D.dirty(12345678901L); return D.strings(); }
    public static int64 runNever() {
        int64 i = 0; int64 sum = 0;
        while (i < 50) { D.dirty(12345678901L + i); sum = sum + D.never(i); i = i + 1; }
        return sum;
    }
    public static int32 run() {
        String c = System.env.get("CASE");
        int64 r = 0L - 1L;
        if (c.equals("arrays")) { r = D.runArrays(); }
        if (c.equals("classes")) { r = D.runClasses(); }
        if (c.equals("strings")) { r = D.runStrings(); }
        if (c.equals("never")) { r = D.runNever(); }
        if (c.equals("leaked")) { r = D.leaked(); }
        System.stdout.println("r=" + r);
        return 0;
    }
    public static int64 leaked() {
        int64 before = Cajeta.liveCount();
        D.classes();
        return Cajeta.liveCount() - before;
    }
}
)CJ";

class DeclaredWithoutValueTests : public ::testing::Test {
protected:
    static fs::path root;
    static void SetUpTestSuite() {
        root = fs::temp_directory_path() / ("cajeta_no_value_" + std::to_string(std::random_device{}()));
        fs::create_directories(root / "src/test");
        fs::create_directories(root / "out");
        std::ofstream(root / "src/test/D.cajeta", std::ios::binary) << kProgram;
        std::string cmd = compilerBinary() + " --emit=exe --opt=O0 -o " + (root / "app").string() + " test.D.run "
            + (root / "src").string() + " " + (root / "out").string() + " > " + (root / "log").string() + " 2>&1";
        EXPECT_EQ(std::system(cajeta_shell(cmd).c_str()), 0) << slurp(root / "log");
    }
    static void TearDownTestSuite() { std::error_code ec; fs::remove_all(root, ec); }

    static std::string run(const std::string& name) {
        std::string cmd = cajeta_env_prefix({{"CASE", name}}) + (root / "app").string()
            + " > " + (root / "said").string() + " 2>&1";
        int status = std::system(cajeta_shell(cmd).c_str());
        return slurp(root / "said") + (status == 0 ? "" : "(crashed)");
    }
};
fs::path DeclaredWithoutValueTests::root;

} // namespace

TEST_F(DeclaredWithoutValueTests, anArrayAssignedOnEachBranch) { EXPECT_EQ(run("arrays"), "r=600\n"); }
TEST_F(DeclaredWithoutValueTests, aClassAssignedOnEachBranch) { EXPECT_EQ(run("classes"), "r=500\n"); }
TEST_F(DeclaredWithoutValueTests, aStringAssignedOnEachBranch) { EXPECT_EQ(run("strings"), "r=14190\n"); }
TEST_F(DeclaredWithoutValueTests, aLocalNeverAssigned) { EXPECT_EQ(run("never"), "r=1225\n"); }
TEST_F(DeclaredWithoutValueTests, eachPassFreesItsValueOnce) { EXPECT_EQ(run("leaked"), "r=0\n"); }
