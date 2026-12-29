// A cpu kernel's buffer accesses, each checked against its buffer's length.

#pragma once

#include <map>
#include <cstdint>

namespace llvm { class Function; class Module; }

namespace cajeta::xpu::cpu {

    // Puts a check before every access of `wrapper`, a kernel's block function, to one of its first
    // `realArgs` arguments (64 at most) and, with `ownMemory`, to memory of the kernel's own: its shared and
    // local arrays. An
    // access that would leave what it points into is not made: the block reports it and returns, and the
    // launch raises; with `trap` the program stops there instead. An access at a place known when the kernel
    // is built costs nothing. Runs after the block is vectorized, for a branch inside a work-item loop would
    // stop that, so one check covers a vector.
    // Answers how many accesses rest on nothing whose size is known, and so go unchecked
    // (CAJETA_XPU_CPU_BOUNDS_NOTE=1 prints each).
    // `blockSizes` is the first of the block's three size arguments and `mostItems` the most work items the
    // kernel declares for a block, 0 for none. With a limit, an access to the kernel's own arrays that is
    // shown to stay inside when the kernel is built gets no check, and a block over the limit runs nothing.
    // `arrayArgs` has a bit for each argument that is an array of buffers (a count, sixteen addresses, each
    // buffer's bytes), `wordArgs` one for each that is the address of a block in a word, with the block's
    // bytes in the launch's lengths.
    unsigned checkBufferAccesses(llvm::Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems,
                                 bool trap, bool ownMemory, uint64_t arrayArgs = 0, uint64_t wordArgs = 0);

    // Marks the buffers of `m`'s kernels that are shown under their stated extents (kernel-buffer-extents 4.1),
    // and gives how many. The proof reads a copy of `m` with helpers inlined and locals promoted, the kernel as
    // written, so `m` itself is changed by the marks alone.
    unsigned showModuleExtents(llvm::Module& m);

    // Whether `block` holds a bounds check that reports a fault.
    bool holdsChecks(const llvm::Function& block);

    // The checks a cpu block still makes at each access, by argument: those inside a loop that is not the
    // checked copy a proof before the loop left behind.
    std::map<unsigned, unsigned> checksLeftInLoops(llvm::Function& block);

    // Marks, as `cajeta.xpu.extent.shown.<argument>`, each buffer argument of `kernel` whose every access is
    // shown under the extent the kernel states of it. `kernel` is scalar code with its helpers inlined and its
    // locals values. Gives how many were marked.
    unsigned showStatedExtents(llvm::Function& kernel);

    // A device kernel, after it is optimized. It is replaced by one that takes, after its own parameters, the
    // bytes of each buffer (the parameters deviceLengthMask names, in order), the address of the process's
    // fault record and a tag for this kernel, and that checks every access to a buffer and to its own shared and
    // local arrays. An access past an end is not made: it goes to spare bytes after the record, or is left out
    // of its mask, the work item goes on, and at its end the tag, the argument and the place go to the record
    // if it is free. `unnamed` counts accesses that rest on nothing known.
    llvm::Function* checkDeviceKernel(llvm::Function& kernel, unsigned& unnamed);

    // The device global a checked kernel's module holds; the launch refuses a kernel whose registration and
    // module disagree about it, since the kernel would read its extra arguments from nothing.
    inline constexpr const char* kDeviceBoundsMark = "__cajeta_xpu_bounds_checked";

    // The most work items a block of a device kernel holds, as the kernel says (`amdgpu-flat-work-group-size`),
    // or 0. The checks' proofs rest on it, so the launch of a checked kernel is held to it.
    unsigned deviceBlockItems(const llvm::Function& kernel);

    // A bit for each parameter of a device kernel that is a buffer and gets its bytes appended.
    uint64_t deviceLengthMask(const llvm::Function& kernel);

    // Run on the scalar block, before its loops are vectorized: marks each of the kernel's own arrays whose
    // every access is shown to stay inside it, and checkBufferAccesses then passes those arrays by. Returns
    // how many it marked.
    unsigned showOwnArrays(llvm::Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems,
                           bool trap);

} // namespace cajeta::xpu::cpu
