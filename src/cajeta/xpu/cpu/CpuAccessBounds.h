// A cpu kernel's buffer accesses, each checked against its buffer's length.

#pragma once

namespace llvm { class Function; }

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
    unsigned checkBufferAccesses(llvm::Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems,
                                 bool trap, bool ownMemory);

    // Run on the scalar block, before its loops are vectorized: marks each of the kernel's own arrays whose
    // every access is shown to stay inside it, and checkBufferAccesses then passes those arrays by. Returns
    // how many it marked.
    unsigned showOwnArrays(llvm::Function& wrapper, unsigned realArgs, unsigned blockSizes, unsigned mostItems,
                           bool trap);

} // namespace cajeta::xpu::cpu
