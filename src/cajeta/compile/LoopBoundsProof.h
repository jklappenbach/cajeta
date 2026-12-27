// Bounds checks proven once, before a loop, where its indexes follow its counter.

#pragma once

#include "llvm/IR/PassManager.h"

namespace cajeta {

    // Gives an innermost loop a second copy without the bounds checks whose first and last index can
    // be worked out before it starts, and enters that copy when all of them are in range. Otherwise the
    // loop as written runs, and stops at the index it always stopped at. A check on an index that comes
    // from data stays in both copies.
    class LoopBoundsProofPass : public llvm::PassInfoMixin<LoopBoundsProofPass> {
        unsigned largest;
    public:
        // `largest`: the instructions of the largest loop that is worth a second copy.
        explicit LoopBoundsProofPass(unsigned largest = 400) : largest(largest) {}
        llvm::PreservedAnalyses run(llvm::Function& f, llvm::FunctionAnalysisManager& am);
    };

} // namespace cajeta
