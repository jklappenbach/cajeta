//
// RawByteRangeTests — Cajeta.loadU64, storeU64 and hashBytes take a byte offset or a length and reach
// memory with it, so they check it against the array as an index is checked, under the same --bounds
// setting (Julian 2026-12-26, open-defects D-22). A store out of range writes nothing.
//

#include <gtest/gtest.h>
#include "../DeathTestUtil.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <memory>

using cajeta_test::CajetaJit;

namespace {

const char* kSource =
    "package test;\n"
    "public final class R {\n"
    "    static int8[] bytes(int64 n) {\n"
    "        R.held #= heap int8[n];\n"
    "        int64 i = 0L;\n"
    "        while (i < n) { R.held[i] = (int8) (i + 1L); i = i + 1L; }\n"
    "        return R.held;\n"
    "    }\n"
    "    static int8[] held;\n"
    "    public static int64 load(int64 n, int64 off) { return Cajeta.loadU64(R.bytes(n), off); }\n"
    "    public static int64 store(int64 n, int64 off) {\n"
    "        int8[] b = R.bytes(n);\n"
    "        Cajeta.storeU64(b, off, -1L);\n"
    "        int64 changed = 0L;\n"
    "        int64 i = 0L;\n"
    "        while (i < n) { if (b[i] != (int8) (i + 1L)) { changed = changed + 1L; } i = i + 1L; }\n"
    "        return changed;\n"
    "    }\n"
    "    public static int64 hash(int64 n, int64 len) { return Cajeta.hashBytes(R.bytes(n), len); }\n"
    "    public static int64 hashAt(int64 n, int64 off, int64 len) { return Cajeta.hashBytes(R.bytes(n), off, len); }\n"
    "}\n";

using Two = int64_t (*)(int64_t, int64_t);
using Three = int64_t (*)(int64_t, int64_t, int64_t);

std::unique_ptr<CajetaJit> compiled(cajeta::BoundsCheck mode) {
    CajetaJit::Options o;
    o.boundsCheckMode = mode;
    return CajetaJit::compile(kSource, "test.R", o);
}

} // namespace

TEST(RawByteRangeTests, everyOffsetInsideTheArrayWorks) {
    auto jit = compiled(cajeta::BoundsCheck::On);
    auto load = jit->lookup<Two>("load");
    auto store = jit->lookup<Two>("store");
    EXPECT_EQ(load(16, 0), 0x0807060504030201LL);
    EXPECT_EQ(load(16, 8), 0x100F0E0D0C0B0A09LL);
    EXPECT_EQ(load(8, 0), 0x0807060504030201LL);
    EXPECT_EQ(store(16, 0), 8);
    EXPECT_EQ(store(16, 5), 8);
    EXPECT_EQ(store(16, 8), 8);
    auto hash = jit->lookup<Two>("hash");
    auto hashAt = jit->lookup<Three>("hashAt");
    EXPECT_EQ(hash(16, 16), hashAt(16, 0, 16));
    EXPECT_EQ(hash(16, 0), hashAt(16, 16, 0));
}

TEST(RawByteRangeTests, anOffsetThatLeavesTheArrayIsNamed) {
    auto jit = compiled(cajeta::BoundsCheck::On);
    auto load = jit->lookup<Two>("load");
    auto store = jit->lookup<Two>("store");
    EXPECT_EXIT(load(16, 9), CAJETA_DIED_BY_ABORT, "array index 16 out of bounds for dimension size 16");
    EXPECT_EXIT(load(16, -1), CAJETA_DIED_BY_ABORT, "array index -1 out of bounds for dimension size 16");
    EXPECT_EXIT(load(7, 0), CAJETA_DIED_BY_ABORT, "array index 7 out of bounds for dimension size 7");
    EXPECT_EXIT(load(0, 0), CAJETA_DIED_BY_ABORT, "out of bounds for dimension size 0");
    EXPECT_EXIT(load(16, INT64_MAX), CAJETA_DIED_BY_ABORT, "out of bounds for dimension size 16");
    EXPECT_EXIT(load(16, INT64_MIN), CAJETA_DIED_BY_ABORT, "out of bounds for dimension size 16");
    EXPECT_EXIT(store(16, 9), CAJETA_DIED_BY_ABORT, "array index 16 out of bounds for dimension size 16");
    EXPECT_EXIT(store(16, -8), CAJETA_DIED_BY_ABORT, "array index -8 out of bounds for dimension size 16");
}

TEST(RawByteRangeTests, aHashedRangeThatLeavesTheArrayIsNamed) {
    auto jit = compiled(cajeta::BoundsCheck::On);
    auto hash = jit->lookup<Two>("hash");
    auto hashAt = jit->lookup<Three>("hashAt");
    EXPECT_EXIT(hash(16, 17), CAJETA_DIED_BY_ABORT, "array index 16 out of bounds for dimension size 16");
    EXPECT_EXIT(hash(16, -1), CAJETA_DIED_BY_ABORT, "out of bounds for dimension size 16");
    EXPECT_EXIT(hashAt(16, 9, 8), CAJETA_DIED_BY_ABORT, "array index 16 out of bounds for dimension size 16");
    EXPECT_EXIT(hashAt(16, -1, 4), CAJETA_DIED_BY_ABORT, "array index -1 out of bounds for dimension size 16");
}

TEST(RawByteRangeTests, trapModeTraps) {
    auto jit = compiled(cajeta::BoundsCheck::Trap);
    auto load = jit->lookup<Two>("load");
    EXPECT_EQ(load(16, 8), 0x100F0E0D0C0B0A09LL);
    EXPECT_EXIT(load(16, 9), CAJETA_DIED_BY_TRAP, "");
}
