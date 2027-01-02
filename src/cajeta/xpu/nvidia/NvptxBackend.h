// NVPTX backend: a device llvm::Module lowered to PTX text, which `ptxas` then
// assembles into a .cubin. Touches no CUDA driver, so it is testable with no GPU.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
    class Module;
    class TargetMachine;
}

namespace cajeta {
namespace xpu {
namespace nvidia {

    inline constexpr const char* kNvptxTriple = "nvptx64-nvidia-cuda";

    // A TargetMachine for an SM arch, or nullptr if nvptx64 is not registered in
    // this LLVM build. Self-initializes the registry, so it needs no Compiler.
    std::unique_ptr<llvm::TargetMachine>
    createNvptxTargetMachine(const std::string& arch = "sm_89");

    // Set the NVPTX triple and `tm`'s DataLayout on `m`, before any device codegen.
    void configureDeviceModule(llvm::Module& m, llvm::TargetMachine& tm);

    // PTX text for `deviceModule`, which configureDeviceModule must already have
    // run over; empty if the target machine cannot emit assembly.
    std::string emitPtx(llvm::Module& deviceModule, llvm::TargetMachine& tm);

    // Replaces each lane read at a runtime index (2 to 16 lanes) by a choice among the lanes, and gives how
    // many: NVPTX would write the vector to the kernel's stack and load one lane back. emitPtx runs it.
    unsigned chooseDynamicLanes(llvm::Module& m);

    // The CUDA `ptxas` assembler: $CUDA_PATH/bin first, then PATH; empty if absent.
    // CUDA_PATH is consulted FIRST so a box whose PATH holds a stale ptxas can be
    // steered without reordering PATH — see kMinPtxasVersion for why that matters.
    std::string findPtxas();

    // A ptxas release, as `ptxas --version` prints it. {0,0} means the version
    // could not be read, which is treated as unknown rather than as old.
    struct PtxasVersion {
        int major = 0;
        int minor = 0;

        constexpr bool unknown() const { return major == 0 && minor == 0; }
        constexpr bool operator==(const PtxasVersion& o) const {
            return major == o.major && minor == o.minor;
        }
        constexpr bool operator!=(const PtxasVersion& o) const { return !(*this == o); }
        // Compared NUMERICALLY on both components: 12.10 is newer than 12.9.
        constexpr bool operator<(const PtxasVersion& o) const {
            return major != o.major ? major < o.major : minor < o.minor;
        }
    };

    // The oldest ptxas cajeta will assemble with. CUDA 12.0's ptxas (12.0.140,
    // what Ubuntu's `nvidia-cuda-toolkit` installs at /usr/bin/ptxas) allocates
    // a loop-invariant local-frame base onto the enclosing loop's induction
    // uniform, so the portable software CooperativeMatrix kernel stores from
    // 1024 bytes past its accumulator — silently, with no ptxas diagnostic.
    // Measured 2026-09-17: 12.0 wrong, 12.9 and 13.3 correct.
    inline constexpr PtxasVersion kMinPtxasVersion{12, 1};

    // The `release X.Y` of `ptxas --version` output; {0,0} when absent.
    PtxasVersion parsePtxasVersion(const std::string& versionText);

    // May cajeta assemble with this release? An UNKNOWN version passes: refusing
    // because `--version` was unreadable would break a working toolchain, and
    // ptxas still rejects PTX it cannot handle. A version known to be below the
    // floor does NOT pass — that one returns wrong answers rather than errors.
    bool ptxasVersionSupported(const PtxasVersion& v);

    // `ptxas --version` for the assembler at `ptxasPath`, or unknown if it
    // cannot be run. Result is cached per path: this shells out.
    PtxasVersion queryPtxasVersion(const std::string& ptxasPath);

    // Shell out to ptxas for a single-arch .cubin; empty bytes on failure. A given
    // `verboseLog` adds `-v` and returns its per-kernel resource report.
    std::vector<uint8_t> assembleCubin(const std::string& ptx,
                                       const std::string& arch = "sm_89",
                                       std::string* verboseLog = nullptr);

    // One kernel's `ptxas -v` report; a field ptxas did not print stays 0.
    struct PtxasKernelStats {
        std::string name;
        unsigned registers = 0;
        unsigned smemBytes = 0;
        unsigned spillStoreBytes = 0;
        unsigned spillLoadBytes = 0;
        unsigned stackBytes = 0;
    };
    std::vector<PtxasKernelStats> parsePtxasVerbose(const std::string& text);

    // ptxas holds a kernel that states `.maxntid` to a register tier that keeps
    // blocks resident, and spills a word rather than pass the tier. Measured on
    // sm_89 with ptxas 13.3 (kernel-patterns 18.1.2): a Q4_K column kernel at
    // 256 threads is held to 80 registers with an 8-byte frame and is
    // spill-free at 84; a 64x64 tile at 128 threads is held to 128 and is
    // spill-free at 132. A stated `.maxnreg` lifts the tier.
    //
    // The registers ptxas used when `st` is that case: a frame of at most
    // kOccupancyCapSpillBytes with spill stores, under a `.maxntid` and no
    // `.maxnreg` in `ptx`, below the register ceiling and below the tier a stated
    // `.minnctapersm` fixes (the author's @Occupancy minResident: 65536 registers
    // over that many blocks of `.maxntid` threads, 128 for two blocks of 256,
    // which no `.maxnreg` lifts). Empty otherwise. A frame
    // with no spill stores is a construct legalized through memory, and a
    // larger frame is real pressure: more registers answer neither.
    inline constexpr unsigned kOccupancyCapSpillBytes = 16;
    inline constexpr unsigned kMaxRegisters = 255;
    // The most registers a thread may have for `minResident` blocks (one when
    // unstated, 0) of `maxntid` threads to fit an SM's 65536 registers;
    // kMaxRegisters when `maxntid` is unstated or the tier is above the ceiling.
    // Past it with a stated residency ptxas ignores `.maxnreg`; past it with
    // none the cubin assembles and a full block then fails to launch
    // (CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES: the gemm256 kernels, 512 threads at
    // 136 registers, measured 2027-01-02). The retry never asks past it.
    unsigned occupancyHardTier(unsigned maxntid, unsigned minResident);
    std::optional<unsigned> occupancyCapRetryBase(const std::string& ptx,
                                                  const PtxasKernelStats& st);

    // `ptx` with `.maxnreg <registers>` stated after each `.maxntid` line.
    std::string withMaxnreg(const std::string& ptx, unsigned registers);

    // assembleCubin with its report, asked again past the occupancy tier when
    // `entryName` spills under it: `.maxnreg` at the registers used plus 8, 16
    // and 24, the first spill-free cubin kept. The first cubin and its report
    // stand when none is. CAJETA_XPU_NVPTX_MAXNREG_RETRY=0 turns the retry off.
    std::vector<uint8_t> assembleCubinPastOccupancyCap(const std::string& ptx,
                                                       const std::string& arch,
                                                       const std::string& entryName,
                                                       std::string* verboseLog);

} // namespace nvidia
} // namespace xpu
} // namespace cajeta
