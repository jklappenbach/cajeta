// Whether a kernel's access is shown under the extent its buffer states (kernel-buffer-extents spec §5).

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace llvm {
    class Argument;
    class DominatorTree;
    class Function;
    class Instruction;
    class LoopInfo;
    class ScalarEvolution;
    class Value;
}

namespace cajeta::xpu::cpu {

    // The lanes in a wave of device kernel `f`, 64 where its build does not say.
    unsigned deviceWaveWidth(const llvm::Function& f);

    // Works on a kernel's scalar code, before its loops are vectorized, where the kernel's own tests still
    // stand around its accesses. An index is taken at its largest: each of its parts at the most the tests,
    // loops, divisions and remainders around it allow. It is shown when that is under the stated extent
    // whatever the sizes are.
    class ExtentProof {
    public:
        ExtentProof(llvm::Function& f, llvm::DominatorTree& dt, llvm::LoopInfo& li, llvm::ScalarEvolution& se);
        ~ExtentProof();

        // Whether `in`'s access of one element of `bytes` bytes at `at` is shown under what `buffer` states.
        // `why`, when given, is told what stopped the proof.
        bool shows(llvm::Instruction* in, llvm::Value* at, uint64_t bytes, llvm::Argument* buffer,
                   std::string* why = nullptr);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };

}
