// Completing a queued template instantiation can queue more of them, which may move the queue: the entry in hand must outlive that.
#include "gtest/gtest.h"
#include "../jit/JitTestHelper.h"

#include <cstdint>
#include <map>
#include <string>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

using cajeta_test::CajetaJit;

namespace {

/** Freed memory is overwritten while this lives, so a read of it fails every time (glibc only). */
struct ScribbleFreed {
#if defined(__GLIBC__)
    ScribbleFreed() { mallopt(M_PERTURB, 0x5a); }
    ~ScribbleFreed() { mallopt(M_PERTURB, 0); }
#endif
};

}  // namespace

TEST(DeferredInstantiationGrowthTests, aCompletionThatQueuesManyMoreKeepsItsOwnEntry) {
    const int kInner = 40;
    std::map<std::string, std::string> sources;
    sources["test.A"] =
        "package test;\n"
        "public final class A {\n"
        "    public static int32 run() { Box<int32> b = heap Box<int32>(); return b.sum(); }\n"
        "}\n";
    std::string fields, inits, sum = "0";
    for (int i = 0; i < kInner; ++i) {
        const std::string n = std::to_string(100 + i);
        fields += "    Tail" + n + "<T> f" + n + ";\n";
        inits += "        this.f" + n + " = heap Tail" + n + "<T>();\n";
        sum += " + this.f" + n + ".one()";
        sources["test.Tail" + n] = "package test;\npublic final class Tail" + n + "<T> {\n    T v;\n    public Tail" + n
            + "() { return; }\n    public int32 one() { return 1; }\n}\n";
    }
    sources["test.Box"] = "package test;\npublic final class Box<T> {\n" + fields + "    public Box() {\n" + inits
        + "    }\n    public int32 sum() { return " + sum + "; }\n}\n";
    ScribbleFreed scribble;
    auto jit = CajetaJit::compile(sources, "test.A");
    EXPECT_EQ(jit->lookup<int32_t (*)()>("run")(), kInner);
}
