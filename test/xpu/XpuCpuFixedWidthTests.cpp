// A cpu kernel's block is vectorized with fixed-width vectors only: its wave width and its access
// checks count lanes when the kernel is built (kernel-buffer-extents, the cpu checks).

#include <gtest/gtest.h>
#include "cajeta/compile/Optimizer.h"

#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Transforms/Vectorize/LoopVectorizationLegality.h>

namespace {

using Kind = llvm::LoopVectorizeHints::ScalableForceKind;

// LoopVectorize's switch for scalable vectors, a process-wide option.
llvm::cl::opt<Kind>* scalableSwitch() {
    auto& opts = llvm::cl::getRegisteredOptions();
    auto it = opts.find("scalable-vectorization");
    return it == opts.end() ? nullptr : static_cast<llvm::cl::opt<Kind>*>(it->second);
}

// What the switch reads while a block's loops are vectorized, with the switch at `set` outside.
Kind seenInsideWith(Kind set) {
    llvm::cl::opt<Kind>* sw = scalableSwitch();
    const Kind was = sw->getValue();
    sw->setValue(set);
    llvm::LLVMContext ctx;
    llvm::Module m("m", ctx);
    auto* f = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false),
                                     llvm::Function::ExternalLinkage, "block", m);
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", f));
    b.CreateRetVoid();
    Kind seen = set;
    cajeta::vectorizeFunction(*f, nullptr, false, {}, nullptr, [&](llvm::Function&) { seen = sw->getValue(); });
    EXPECT_EQ(sw->getValue(), set);
    sw->setValue(was);
    return seen;
}

} // namespace

TEST(XpuCpuFixedWidthTests, aKernelBlockIsVectorizedWithFixedWidthVectorsOnly) {
    ASSERT_NE(scalableSwitch(), nullptr);
    EXPECT_EQ(seenInsideWith(llvm::LoopVectorizeHints::SK_Unspecified), llvm::LoopVectorizeHints::SK_FixedWidthOnly);
    EXPECT_EQ(seenInsideWith(llvm::LoopVectorizeHints::SK_PreferScalable), llvm::LoopVectorizeHints::SK_FixedWidthOnly);
}

TEST(XpuCpuFixedWidthTests, theSwitchIsLeftAsItWasForOtherCode) {
    llvm::cl::opt<Kind>* sw = scalableSwitch();
    ASSERT_NE(sw, nullptr);
    const Kind was = sw->getValue();
    seenInsideWith(llvm::LoopVectorizeHints::SK_PreferScalable);
    EXPECT_EQ(sw->getValue(), was);
}
