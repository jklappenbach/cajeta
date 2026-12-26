// A Vulkan launch writes descriptors only for the bindings its module references
// (kernel-patterns 10.2.1.5.6): a templated kernel carries parameters no stage reads.
// Pure scan of the module; no device.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

extern "C" uint64_t __cajeta_xpu_vk_spv_used_mask(const uint32_t* w, size_t nwords);

namespace {

void op(std::vector<uint32_t>& w, uint32_t code, std::initializer_list<uint32_t> operands) {
    w.push_back((uint32_t) ((operands.size() + 1) << 16) | code);
    w.insert(w.end(), operands);
}

// Three storage buffers, ids 50, 51 and 52 at bindings 0, 1 and 2, all named, decorated and
// listed in the entry point's interface; `uses` appends the function's instructions.
template <class Uses> std::vector<uint32_t> module(Uses uses) {
    std::vector<uint32_t> w = {0x07230203u, 0x00010600u, 0, 100, 0};
    op(w, 15 /*OpEntryPoint*/, {5, 40, 0x6e69616d, 0, 50, 51, 52});
    for (uint32_t b = 0; b < 3; b++) {
        op(w, 5 /*OpName*/, {50 + b, 0x62});
        op(w, 71 /*OpDecorate*/, {50 + b, 34 /*DescriptorSet*/, 0});
        op(w, 71 /*OpDecorate*/, {50 + b, 33 /*Binding*/, b});
    }
    for (uint32_t b = 0; b < 3; b++) op(w, 59 /*OpVariable*/, {30, 50 + b, 12});
    uses(w);
    return w;
}

uint64_t mask(const std::vector<uint32_t>& w) { return __cajeta_xpu_vk_spv_used_mask(w.data(), w.size()); }

}  // namespace

TEST(XpuVulkanUsedBindings, aBindingNoInstructionReferencesIsNotUsed) {
    auto w = module([](std::vector<uint32_t>& m) {
        op(m, 65 /*OpAccessChain*/, {31, 60, 50, 10});
        op(m, 65 /*OpAccessChain*/, {31, 61, 52, 10});
    });
    EXPECT_EQ(0b101u, mask(w));
}

TEST(XpuVulkanUsedBindings, aBindingPassedToAFunctionOrSelectedIsUsed) {
    auto w = module([](std::vector<uint32_t>& m) {
        op(m, 57 /*OpFunctionCall*/, {20, 62, 41, 51});
        op(m, 169 /*OpSelect*/, {31, 63, 12, 50, 52});
    });
    EXPECT_EQ(0b111u, mask(w));
}

TEST(XpuVulkanUsedBindings, namesDecorationsAndTheInterfaceAreNotUses) {
    auto w = module([](std::vector<uint32_t>&) {});
    EXPECT_EQ(0u, mask(w));
}

TEST(XpuVulkanUsedBindings, twoVariablesAtOneBindingUseItWhenEitherIsReferenced) {
    auto w = module([](std::vector<uint32_t>& m) {
        op(m, 71 /*OpDecorate*/, {53, 33 /*Binding*/, 1});
        op(m, 59 /*OpVariable*/, {30, 53, 12});
        op(m, 65 /*OpAccessChain*/, {31, 60, 53, 10});
    });
    EXPECT_EQ(0b010u, mask(w));
}

// A module the scan cannot read keeps every binding.
TEST(XpuVulkanUsedBindings, aBadModuleUsesEveryBinding) {
    std::vector<uint32_t> junk = {1, 2, 3, 4, 5, 6, 7};
    EXPECT_EQ(~0ull, mask(junk));
    auto w = module([](std::vector<uint32_t>& m) { m.push_back((90u << 16) | 65u); });
    EXPECT_EQ(~0ull, mask(w));
}
