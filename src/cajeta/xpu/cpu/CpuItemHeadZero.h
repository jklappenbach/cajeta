#pragma once

namespace cajeta {
namespace xpu {
namespace cpu {

/// The inline-asm text that marks the start of a scalar work item for {@link registerItemHeadZero}'s pass.
extern const char* const kItemHeadMarker;

/// Registers the x86 machine pass that zeroes, at each marker, the general registers dead there. Idempotent.
void registerItemHeadZero();

} // namespace cpu
} // namespace xpu
} // namespace cajeta
