//
// NpioTests — cajeta.math.npio reads the files numpy writes, and a file that lies about its sizes is an
// IoException: nothing outside the file is read or allocated for. Found 2026-12-26: numpy's savez left
// the local sizes at 0xFFFFFFFF, which the reader believed, and a .npy whose shape was larger than its
// data read on past the buffer.
//

#include <gtest/gtest.h>
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using cajeta_test::CajetaJit;

namespace {

using Bytes = std::string;

void u16(Bytes& b, uint32_t v) { b += (char) (v & 255); b += (char) ((v >> 8) & 255); }
void u32(Bytes& b, uint64_t v) { u16(b, (uint32_t) v & 0xFFFF); u16(b, (uint32_t) (v >> 16) & 0xFFFF); }
void u64(Bytes& b, uint64_t v) { u32(b, v & 0xFFFFFFFFu); u32(b, v >> 32); }

// A version 1 .npy image of three float64, with the header `dict`, or with one that claims `shape`.
Bytes npyOf(std::string dict) {
    while ((10 + dict.size() + 1) % 64) dict += ' ';
    dict += '\n';
    Bytes b = std::string("\x93NUMPY\x01\x00", 8);
    u16(b, (uint32_t) dict.size());
    b += dict;
    for (double v : {1.5, 2.5, 3.5}) b.append(reinterpret_cast<const char*>(&v), 8);
    return b;
}
Bytes npy(const std::string& shape) {
    return npyOf("{'descr': '<f8', 'fortran_order': False, 'shape': " + shape + ", }");
}

struct Zip {
    uint64_t size = 0;          // the member's size in the central directory; 0 is the true one
    uint64_t header = 0;        // its local header's place
    uint32_t method = 0;
    bool directory64 = false;   // sizes in the central zip64 field too
};

// numpy.savez's layout: the local header's sizes at 0xFFFFFFFF with a zip64 field, the directory's real.
Bytes npz(const Bytes& member, const Zip& z = {}) {
    uint64_t size = z.size ? z.size : member.size();
    Bytes b;
    u32(b, 0x04034b50); u16(b, 45); u16(b, 0); u16(b, z.method); u32(b, 0); u32(b, 0);
    u32(b, 0xFFFFFFFFu); u32(b, 0xFFFFFFFFu); u16(b, 5); u16(b, 20); b += "a.npy";
    u16(b, 1); u16(b, 16); u64(b, member.size()); u64(b, member.size());
    b += member;
    uint64_t at = b.size();
    u32(b, 0x02014b50); u16(b, 45); u16(b, 45); u16(b, 0); u16(b, z.method); u32(b, 0); u32(b, 0);
    u32(b, z.directory64 ? 0xFFFFFFFFu : size); u32(b, z.directory64 ? 0xFFFFFFFFu : size);
    u16(b, 5); u16(b, z.directory64 ? 20 : 0); u16(b, 0); u16(b, 0); u16(b, 0); u32(b, 0); u32(b, z.header);
    b += "a.npy";
    if (z.directory64) { u16(b, 1); u16(b, 16); u64(b, size); u64(b, size); }
    uint64_t end = b.size();
    u32(b, 0x06054b50); u16(b, 0); u16(b, 0); u16(b, 1); u16(b, 1); u32(b, end - at); u32(b, at); u16(b, 0);
    return b;
}

// One program for every case: 7 when the three values come back, 5 for an empty array, 1 when an IoException does, else 2.
class NpioTests : public ::testing::Test {
protected:
    static std::unique_ptr<CajetaJit> jit;
    static std::string path;

    static void SetUpTestSuite() {
        path = (std::filesystem::temp_directory_path() / "cajeta_npio_case.bin").generic_string();
        std::string src =
            "package test;\n"
            "import cajeta.math.Tensor;\n"
            "import cajeta.math.npio.Npy;\n"
            "import cajeta.math.npio.Npz;\n"
            "import cajeta.io.file.IoException;\n"
            "public final class N {\n"
            "    static int32 verdict(Tensor<float64> t) {\n"
            "        if (t.size() == 0L) { return 5; }\n"
            "        if (t.size() != 3L || t.flatGet(0L) != 1.5 || t.flatGet(1L) != 2.5 || t.flatGet(2L) != 3.5) { return 2; }\n"
            "        return 7;\n"
            "    }\n"
            "    public static int32 npy() {\n"
            "        try { Tensor<float64> t #= Npy.loadF64(\"" + path + "\"); return N.verdict(t); }\n"
            "        catch (IoException e) { return 1; }\n"
            "    }\n"
            "    public static int32 square() {\n"
            "        try { Tensor<float64> t #= Npy.loadF64(\"" + path + "\"); return (int32) t.size(); }\n"
            "        catch (IoException e) { return 1; }\n"
            "    }\n"
            "    public static int32 npz() {\n"
            "        try { Tensor<float64> t #= Npz.loadF64(\"" + path + "\", \"a\"); return N.verdict(t); }\n"
            "        catch (IoException e) { return 1; }\n"
            "    }\n"
            "    public static int32 other() {\n"
            "        try { Tensor<float64> t #= Npz.loadF64(\"" + path + "\", \"b\"); return N.verdict(t); }\n"
            "        catch (IoException e) { return 1; }\n"
            "    }\n"
            "}\n";
        jit = CajetaJit::compile(src, "test.N");
    }
    static void TearDownTestSuite() { jit.reset(); std::filesystem::remove(path); }

    static int run(const char* fn, const Bytes& bytes) {
        std::ofstream(path, std::ios::binary) << bytes;
        return jit->lookup<int32_t (*)()>(fn)();
    }
};
std::unique_ptr<CajetaJit> NpioTests::jit;
std::string NpioTests::path;

} // namespace

TEST_F(NpioTests, readsWhatNumpySaves) {
    EXPECT_EQ(run("npy", npy("(3,)")), 7);
    EXPECT_EQ(run("npz", npz(npy("(3,)"))), 7);
}

TEST_F(NpioTests, anEmptyArrayIsNoError) {
    EXPECT_EQ(run("npy", npy("(5, 0)")), 5);
    EXPECT_EQ(run("npy", npy("(0,)")), 5);
    EXPECT_EQ(run("npy", npy("(4611686018427, 4611686018427, 0)")), 1);
}

TEST_F(NpioTests, readsSizesFromTheDirectorysZip64Field) {
    Zip z; z.directory64 = true;
    EXPECT_EQ(run("npz", npz(npy("(3,)"), z)), 7);
}

TEST_F(NpioTests, readsAnArchiveWithAComment) {
    Bytes b = npz(npy("(3,)"));
    b[b.size() - 2] = 5;
    EXPECT_EQ(run("npz", b + "hello"), 7);
}

TEST_F(NpioTests, aShapeLargerThanTheFileIsAnError) {
    for (const char* shape : {"(4,)", "(90000,)", "(3, 2)", "(4611686018427387904,)", "(4294967296, 4294967296)",
                              "(99999999999999999999999,)", "(1, 1, 1, 1, 1, 1, 1, 1, 3)"})
        EXPECT_EQ(run("npy", npy(shape)), 1) << shape;
}

TEST_F(NpioTests, aDamagedImageIsAnError) {
    Bytes good = npy("(3,)");
    for (size_t keep : {size_t(0), size_t(5), size_t(11), size_t(40), good.size() - 1})
        EXPECT_EQ(run("npy", good.substr(0, keep)), 1) << keep << " bytes";
    EXPECT_EQ(run("npy", npy("3")), 1);
    EXPECT_EQ(run("npy", "PK" + good.substr(2)), 1);
}

// open-defects D-24: neither was read, so these loaded as wrong numbers.
TEST_F(NpioTests, anotherTypeOrOrderIsAnError) {
    for (const char* descr : {"'<i8'", "'>f8'", "'<u8'", "'<f4'", "'<c8'", "'f8'", "'<f8x'", "[('a', '<f8')]", "''"})
        EXPECT_EQ(run("npy", npyOf(std::string("{'descr': ") + descr + ", 'fortran_order': False, 'shape': (3,), }")), 1)
            << descr;
    EXPECT_EQ(run("npy", npyOf("{'descr': '<f8', 'fortran_order': True, 'shape': (3, 1, 1), }")), 7);
    EXPECT_EQ(run("npy", npyOf("{'descr': '<f8', 'fortran_order': True, 'shape': (0, 4, 2), }")), 5);
    EXPECT_EQ(run("npy", npyOf("{'descr': '<f8', 'fortran_order': True, 'shape': (3,), }")), 7);
    EXPECT_EQ(run("npz", npz(npyOf("{'descr': '<i8', 'fortran_order': False, 'shape': (3,), }"))), 1);
}

TEST_F(NpioTests, aColumnOrderedMatrixIsAnError) {
    EXPECT_EQ(run("square", npyOf("{'descr': '<f8', 'fortran_order': True, 'shape': (1, 3), }")), 3);
    std::string dict = "{'descr': '<f8', 'fortran_order': True, 'shape': (2, 2), }";
    Bytes four = npyOf(dict);
    double v = 4.5;
    four.append(reinterpret_cast<const char*>(&v), 8);
    EXPECT_EQ(run("square", four), 1);
    four.replace(four.find("True"), 4, "'no'");
    EXPECT_EQ(run("square", four), 1);
}

TEST_F(NpioTests, theHeadersKeysComeInAnyOrderAndEitherQuote) {
    EXPECT_EQ(run("npy", npyOf("{\"shape\": (3,), \"fortran_order\":False, \"descr\":\"<f8\"}")), 7);
    EXPECT_EQ(run("npy", npyOf("{'fortran_order': False, 'shape': (3,), }")), 1);
    EXPECT_EQ(run("npy", npyOf("{'descr': '<f8', 'shape': (3,), }")), 1);
    EXPECT_EQ(run("npy", npyOf("{'shape': (3,), 'fortran_order': False, 'descr'")), 1);
}

TEST_F(NpioTests, aMemberOutsideTheArchiveIsAnError) {
    Bytes good = npy("(3,)");
    Zip big; big.size = 0xFFFFFFF0u;
    Zip big64; big64.size = 0xFFFFFFFFFFFFFFF0ull; big64.directory64 = true;
    Zip away; away.header = 0x7FFFFFF0u;
    Zip packed; packed.method = 8;
    EXPECT_EQ(run("npz", npz(good, big)), 1);
    EXPECT_EQ(run("npz", npz(good, big64)), 1);
    EXPECT_EQ(run("npz", npz(good, away)), 1);
    EXPECT_EQ(run("npz", npz(good, packed)), 1);
    EXPECT_EQ(run("npz", good), 1);
    EXPECT_EQ(run("npz", ""), 1);
    EXPECT_EQ(run("other", npz(good)), 1);
}
