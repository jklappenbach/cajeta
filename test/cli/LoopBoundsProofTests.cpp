//
// LoopBoundsProofTests — a loop's bounds checks are tested once, before it, where its indexes follow its
// counter (compile/LoopBoundsProof, open-defects D-22). A loop that stays in range answers as it did, and
// one that does not stops at the same index with the same message: each case runs in two builds of one
// program, with the pass and without it, and they must agree to the byte.
//

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>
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

// CASE is "kind,n,sizeA,sizeB,start,step,offset"; an array of size -1 is null.
const char* kProgram = R"CJ(package t;
import cajeta.lang.String;
public class L {
    @NoInline static int64 read(int32[] a, int64 n, int64 start, int64 step, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { s = s * 31L + (int64) a[i + off]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 two(int32[] a, int32[] b, int64 n, int64 start, int64 off) {
        int64 i = start;
        while (i < n) { a[i] = a[i] + b[i + off]; i = i + 1L; }
        return L.all(a);
    }
    @NoInline static int64 by3(int32[] a, int64 n, int64 start) {
        int64 s = 0L; int64 i = start;
        while (i + 3L <= n) { s = s * 31L + (int64) (a[i] + a[i + 2L]); i = i + 3L; }
        return s;
    }
    @NoInline static int64 down(int32[] a, int64 n, int64 off) {
        int64 s = 0L; int64 i = n - 1L;
        while (i >= 0L) { s = s * 31L + (int64) a[i + off]; i = i - 1L; }
        return s;
    }
    @NoInline static int64 narrow(int32[] a, int32 n, int32 start, int32 off) {
        int64 s = 0L; int32 i = start;
        while (i < n) { s = s * 31L + (int64) a[i + off]; i = i + 1; }
        return s;
    }
    @NoInline static int64 through(int32[] a, int32[] b, int64 n, int64 start) {
        int64 s = 0L; int64 i = start;
        while (i < n) { s = s * 31L + (int64) a[b[i]]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 leaves(int32[] a, int64 n, int64 start, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { if (a[i + off] == 7) { return s + 1000L; } s = s + 1L; i = i + 1L; }
        return s;
    }
    @NoInline static int64 guarded(int32[] a, int32[] b, int64 n, int64 start, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { if (b[i] > 2) { s = s * 31L + (int64) a[i + off]; } i = i + 1L; }
        return s;
    }
    @NoInline static int64 words(int8[] a, int8[] b, int64 n, int64 start, int64 off) {
        int64 k = start;
        while (k + 8L <= n) { Cajeta.storeU64(a, k, Cajeta.loadU64(b, k + off)); k = k + 8L; }
        int64 s = 0L; int64 i = 0L;
        while (i < a.count()) { s = s * 31L + (int64) a[i]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 maybe(int32[] a, int32[] b, int64 n, int64 start, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { if (b[i] == 3) { return s; } s = s * 31L + (int64) a[i + off]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 strided(int32[] a, int64[] shape, int64 n, int64 start) {
        int64 s = 0L; int64 i = start;
        while (i < n) { s = s * 31L + (int64) a[shape[0] + i * shape[1]]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 scaled(int32[] a, int32 n, int32 start, int64 step, int64 off) {
        int64 s = 0L; int32 i = start;
        while (i < n) { s = s * 31L + (int64) a[(int64) i * step + off]; i = i + 1; }
        return s;
    }
    @NoInline static int64 wide(int32[] a, uint32 n, uint32 start, int64 off) {
        int64 s = 0L; uint32 i = start;
        while (i < n) { s = s * 31L + (int64) a[(int64) i * 2L + off]; i = i + (uint32) 1; }
        return s;
    }
    @NoInline static int64 falling(int32[] a, int32 n, int64 off) {
        int64 s = 0L; int32 i = n - 1;
        while (i >= 0) { s = s * 31L + (int64) a[(int64) i * 4L + off]; i = i - 1; }
        return s;
    }
    @NoInline static int64 halved(int32[] a, int64 n, int64 start, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { s = s * 31L + (int64) a[(i * 6L + off) / 4L]; i = i + 1L; }
        return s;
    }
    @NoInline static int64 stencil(int32[] a, int64 n, int64 start, int64 off) {
        int64 s = 0L; int64 i = start;
        while (i < n) { s = s * 31L + (int64) (a[i + off - 2L] + a[i + off] + a[i + off + 1L] + a[i + off + 5L]); i = i + 1L; }
        return s;
    }
    @NoInline static int64 stencil32(int32[] a, int32 n, int32 start, int64 off) {
        int64 s = 0L; int32 i = start;
        while (i < n) { s = s * 31L + (int64) (a[(int64) i * 2L + off - 1L] + a[(int64) i * 2L + off + 3L]); i = i + 1; }
        return s;
    }
    static int64 all(int32[] a) { int64 s = 0L; for (int32 v : a) { s = s * 31L + (int64) v; } return s; }
    static #int32[] ints(int64 n) {
        if (n < 0L) { return null; }
        int32[] a = heap int32[n]; int64 i = 0L;
        while (i < n) { a[i] = (int32) ((i * 7L + 3L) % 11L); i = i + 1L; }
        return #a;
    }
    static #int8[] bytes(int64 n) {
        if (n < 0L) { return null; }
        int8[] a = heap int8[n]; int64 i = 0L;
        while (i < n) { a[i] = (int8) (i * 5L + 1L); i = i + 1L; }
        return #a;
    }
    static int64 field(String s, int32 want) {
        int32 at = 0; int32 k = 0; int64 v = 0L; boolean minus = false; int32 len = (int32) s.count();
        while (k < len) {
            int8 c = s.charAt(k);
            if (c == (int8) 44) { at = at + 1; }
            else if (at == want) { if (c == (int8) 45) { minus = true; } else { v = v * 10L + (int64) c - 48L; } }
            k = k + 1;
        }
        if (minus) { return 0L - v; }
        return v;
    }
    public static int32 run() {
        String c = System.env.get("CASE");
        int64 kind = L.field(c, 0); int64 n = L.field(c, 1); int64 sa = L.field(c, 2); int64 sb = L.field(c, 3);
        int64 start = L.field(c, 4); int64 step = L.field(c, 5); int64 off = L.field(c, 6);
        int64 r = 0L;
        if (kind == 8L) {
            int8[] p #= L.bytes(sa); int8[] q #= L.bytes(sb);
            r = L.words(p, q, n, start, off);
        } else {
            int32[] a #= L.ints(sa); int32[] b #= L.ints(sb);
            if (kind == 0L) { r = L.read(a, n, start, step, off); }
            if (kind == 1L) { r = L.two(a, b, n, start, off); }
            if (kind == 2L) { r = L.by3(a, n, start); }
            if (kind == 3L) { r = L.down(a, n, off); }
            if (kind == 4L) { r = L.narrow(a, (int32) n, (int32) start, (int32) off); }
            if (kind == 5L) { r = L.through(a, b, n, start); }
            if (kind == 6L) { r = L.leaves(a, n, start, off); }
            if (kind == 10L) {
                int64[] shape = heap int64[sb]; if (sb > 0L) { shape[0] = off; } if (sb > 1L) { shape[1] = step; }
                r = L.strided(a, shape, n, start);
            }
            if (kind == 15L) { r = L.stencil(a, n, start, off); }
            if (kind == 16L) { r = L.stencil32(a, (int32) n, (int32) start, off); }
            if (kind == 14L) { r = L.halved(a, n, start, off); }
            if (kind == 11L) { r = L.scaled(a, (int32) n, (int32) start, step, off); }
            if (kind == 12L) { r = L.wide(a, (uint32) n, (uint32) start, off); }
            if (kind == 13L) { r = L.falling(a, (int32) n, off); }
            if (kind == 9L) { r = L.maybe(a, b, n, start, off); }
            if (kind == 7L) { r = L.guarded(a, b, n, start, off); }
        }
        System.stdout.println("r=" + r);
        return 0;
    }
}
)CJ";

class LoopBoundsProofTests : public ::testing::Test {
protected:
    static fs::path root;
    static std::string notes;

    static void SetUpTestSuite() {
        root = fs::temp_directory_path() / ("cajeta_loop_bounds_" + std::to_string(std::random_device{}()));
        fs::create_directories(root / "src/t");
        std::ofstream(root / "src/t/L.cajeta", std::ios::binary) << kProgram;
        notes = build("proven", {{"CAJETA_BOUNDS_NOTE", "1"}});
        build("plain", {{"CAJETA_NO_BOUNDS_PROOF", "1"}});
    }
    static void TearDownTestSuite() { std::error_code ec; fs::remove_all(root, ec); }

    static std::string build(const std::string& name,
                             std::initializer_list<std::pair<const char*, std::string>> env) {
        fs::create_directories(root / name);
        fs::path log = root / (name + ".log");
        std::string cmd = cajeta_env_prefix(env) + compilerBinary()
            + " --emit=exe --release --opt=O3 --bounds=on -o " + (root / name / "app").string()
            + " t.L.run " + (root / "src").string() + " " + (root / name).string()
            + " > " + log.string() + " 2>&1";
        EXPECT_EQ(std::system(cajeta_shell(cmd).c_str()), 0) << slurp(log);
        return slurp(log);
    }

    // What the program printed for `c`, up to the first line of a crash report's own detail.
    static std::string said(const std::string& name, const std::string& c) {
        fs::path out = root / "out.txt";
        std::string cmd = cajeta_env_prefix({{"CASE", c}}) + (root / name / "app").string()
            + " > " + out.string() + " 2>&1";
        int status = std::system(cajeta_shell(cmd).c_str());
        std::istringstream in(slurp(out));
        std::string line, kept;
        while (std::getline(in, line)) {
            if (line.rfind("r=", 0) == 0 || line.find("array index") != std::string::npos) kept += line;
            if (line.find("SIGSEGV") != std::string::npos) kept += "null array";
        }
        return kept + (status == 0 ? "" : " (stopped)");
    }

    static void agree(const std::string& c) {
        EXPECT_EQ(said("proven", c), said("plain", c)) << "case " << c;
    }
};
fs::path LoopBoundsProofTests::root;
std::string LoopBoundsProofTests::notes;

} // namespace

TEST_F(LoopBoundsProofTests, theLoopsWithAKnownRangeAreSplit) {
    for (const char* f : {"::read(", "::two(", "::by3(", "::down(", "::words(", "::leaves(", "::guarded(", "::strided(", "::narrow(", "::scaled(", "::wide(", "::falling(", "::halved(", "::stencil(", "::stencil32("}) {
        bool split = false;
        std::istringstream in(notes);
        for (std::string line; std::getline(in, line);)
            if (line.find(f) != std::string::npos && line.find(": split") != std::string::npos) split = true;
        EXPECT_TRUE(split) << f << "\n" << notes;
    }
}

TEST_F(LoopBoundsProofTests, aLoopPastTheEndStopsAtTheSameIndex) {
    EXPECT_EQ(said("proven", "0,10,10,0,0,1,0"), said("plain", "0,10,10,0,0,1,0"));
    EXPECT_NE(said("proven", "0,11,10,0,0,1,0").find("array index 10 out of bounds for dimension size 10"), std::string::npos);
    EXPECT_NE(said("proven", "0,5,10,0,-1,1,0").find("array index -1 out of bounds for dimension size 10"), std::string::npos);
    EXPECT_NE(said("proven", "8,24,24,20,0,8,0").find("out of bounds for dimension size 20"), std::string::npos);
}

TEST_F(LoopBoundsProofTests, theCornersAgree) {
    const char* cases[] = {
        "0,0,0,0,0,1,0", "0,0,-1,0,0,1,0", "0,1,-1,0,0,1,0", "0,9223372036854775807,8,0,0,1,0",
        "0,9223372036854775807,8,0,9223372036854775800,1,0", "0,4,8,0,0,1,9223372036854775806",
        "0,4,8,0,0,1,-9223372036854775807", "1,8,8,4,0,1,0", "1,8,4,8,0,1,0", "1,8,8,-1,0,1,0", "1,0,8,-1,0,1,0",
        "2,9223372036854775807,8,0,0,3,0", "2,9223372036854775805,8,0,0,3,0", "2,3,3,0,0,3,0", "2,4,3,0,0,3,0",
        "2,3,2,0,0,3,0", "3,0,4,0,0,-1,0", "3,4,4,0,0,-1,0", "3,5,4,0,0,-1,0", "3,4,4,0,0,-1,-1",
        "4,2147483647,8,0,2147483640,1,0", "4,8,8,0,0,1,0", "4,9,8,0,0,1,0", "4,8,8,0,-3,1,0", "4,8,8,0,-3,1,3",
        "5,8,11,8,0,1,0", "5,8,5,8,0,1,0", "6,50,5,0,0,1,0", "6,50,20,0,0,1,0", "7,8,2,8,0,1,0", "7,3,1,8,0,1,0",
        "8,9223372036854775807,32,32,0,8,0", "8,9223372036854775800,32,32,0,8,0", "8,32,32,32,0,8,1", "8,7,4,4,0,8,0",
        "8,32,32,32,-8,8,0", "10,8,64,2,0,8,0", "10,9,64,2,0,8,0", "10,8,64,1,0,8,0", "10,8,64,0,0,8,0", "10,0,64,0,0,8,0", "10,8,64,2,0,-8,56",
        "10,8,64,2,0,0,63", "10,4,64,2,0,4611686018427387904,0", "10,9,64,2,0,-8,56", "11,8,24,0,0,3,0", "11,8,22,0,0,3,0", "11,8,24,0,0,3,1", "11,8,24,0,-1,3,3", "11,8,24,0,-1,3,0", "11,8,24,0,0,-3,21",
        "11,8,24,0,0,-3,20", "11,2147483647,24,0,2147483640,3,-6442450920", "11,2147483647,24,0,2147483640,3,-6442450910",
        "11,8,24,0,0,0,23", "11,8,24,0,0,0,24", "11,8,24,0,0,4611686018427387904,0", "11,0,-1,0,0,3,0", "11,3,-1,0,0,3,0",
        "12,8,16,0,0,1,0", "12,8,15,0,0,1,0", "12,8,16,0,0,1,1", "12,4294967295,16,0,4294967290,1,-8589934580",
        "12,4294967295,16,0,4294967290,1,-8589934570", "12,8,16,0,0,1,-1", "12,0,16,0,5,1,0",
        "14,8,12,0,0,1,0", "14,8,10,0,0,1,0", "14,8,12,0,0,1,7", "14,8,12,0,-1,1,6", "14,8,12,0,-1,1,0", "14,8,12,0,-1,1,3",
        "14,9223372036854775807,12,0,9223372036854775800,1,0", "14,2000000000000,12,0,1099511627776,1,0",
        "14,183251937970,12,0,183251937962,1,0", "14,0,-1,0,0,1,0", "14,3,-1,0,0,1,0", "14,8,11,0,0,1,0",
        "15,8,13,0,0,1,2", "15,8,12,0,0,1,2", "15,8,13,0,0,1,1", "15,8,13,0,0,1,3", "15,8,14,0,1,1,1", "15,8,13,0,2,1,0",
        "15,0,-1,0,0,1,2", "15,9223372036854775807,13,0,9223372036854775800,1,2", "15,8,13,0,0,1,-9223372036854775807",
        "16,6,14,0,0,1,1", "16,6,13,0,0,1,1", "16,6,14,0,0,1,0", "16,6,14,0,0,1,2", "16,2147483647,14,0,2147483640,1,-4294967279",
        "16,0,-1,0,0,1,1",
        "13,6,24,0,0,1,0", "13,6,21,0,0,1,0", "13,6,20,0,0,1,0", "13,6,24,0,0,1,-1", "13,0,24,0,0,1,0", "13,6,24,0,0,1,4",
        "9,8,-1,8,0,1,0", "9,8,-1,8,1,1,0", "9,8,3,8,1,1,0", "8,32,32,32,3,8,-3"};
    for (const char* c : cases) agree(c);
}

TEST_F(LoopBoundsProofTests, randomShapesAgree) {
    std::mt19937_64 rng(20261226);
    auto pick = [&](int64_t lo, int64_t hi) { return lo + (int64_t) (rng() % (uint64_t) (hi - lo + 1)); };
    int stopped = 0, finished = 0;
    for (int i = 0; i < 400; ++i) {
        std::string c = std::to_string(pick(0, 16)) + "," + std::to_string(pick(0, 40)) + ","
            + std::to_string(pick(0, 44)) + "," + std::to_string(pick(0, 44)) + "," + std::to_string(pick(-2, 12))
            + "," + std::to_string(pick(-3, 9)) + "," + std::to_string(pick(-4, 6));
        std::string a = said("proven", c), b = said("plain", c);
        ASSERT_EQ(a, b) << "case " << c;
        (a.find("stopped") == std::string::npos ? finished : stopped)++;
    }
    EXPECT_GT(stopped, 60);
    EXPECT_GT(finished, 60);
}
