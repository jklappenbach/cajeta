// A cpu kernel's block is vectorized with fixed-width vectors only: its wave width and its access
// checks count lanes when the kernel is built (kernel-buffer-extents, the cpu checks).

#include <gtest/gtest.h>
#include "cajeta/compile/Optimizer.h"

#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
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

namespace {

// Whether every loop of `f` says it is vectorized; `count` gets how many loops there are.
bool allLoopsSealed(llvm::Function& f, unsigned* count) {
    llvm::DominatorTree dt(f);
    llvm::LoopInfo li(dt);
    *count = 0;
    bool all = true;
    for (llvm::Loop* loop : li.getLoopsInPreorder()) {
        ++*count;
        all = all && llvm::getBooleanLoopAttribute(loop, "llvm.loop.isvectorized");
    }
    return all;
}

} // namespace

// A finished kernel block is not vectorized a second time by a later pipeline (open-defects D-30): every
// loop of it, nested ones too, is marked, and a loop that is marked already is left as it is.
TEST(XpuCpuSealedLoops, everyLoopOfABlockIsMarkedVectorized) {
    llvm::LLVMContext ctx;
    llvm::Module m("m", ctx);
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    auto* f = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), {i32}, false),
                                     llvm::Function::ExternalLinkage, "block", m);
    auto* entry = llvm::BasicBlock::Create(ctx, "entry", f);
    auto* outer = llvm::BasicBlock::Create(ctx, "outer", f);
    auto* inner = llvm::BasicBlock::Create(ctx, "inner", f);
    auto* latch = llvm::BasicBlock::Create(ctx, "latch", f);
    auto* done = llvm::BasicBlock::Create(ctx, "done", f);
    llvm::IRBuilder<> b(entry);
    b.CreateBr(outer);
    b.SetInsertPoint(outer);
    auto* i = b.CreatePHI(i32, 2, "i");
    b.CreateBr(inner);
    b.SetInsertPoint(inner);
    auto* j = b.CreatePHI(i32, 2, "j");
    auto* jn = b.CreateAdd(j, b.getInt32(1));
    b.CreateCondBr(b.CreateICmpULT(jn, f->getArg(0)), inner, latch);
    b.SetInsertPoint(latch);
    auto* in = b.CreateAdd(i, b.getInt32(1));
    b.CreateCondBr(b.CreateICmpULT(in, f->getArg(0)), outer, done);
    b.SetInsertPoint(done);
    b.CreateRetVoid();
    i->addIncoming(b.getInt32(0), entry);
    i->addIncoming(in, latch);
    j->addIncoming(b.getInt32(0), outer);
    j->addIncoming(jn, inner);

    unsigned loops = 0;
    EXPECT_FALSE(allLoopsSealed(*f, &loops));
    EXPECT_EQ(loops, 2u);
    cajeta::sealLoops(*f);
    EXPECT_TRUE(allLoopsSealed(*f, &loops));
    EXPECT_EQ(loops, 2u);
    cajeta::sealLoops(*f);
    EXPECT_TRUE(allLoopsSealed(*f, &loops));
}
