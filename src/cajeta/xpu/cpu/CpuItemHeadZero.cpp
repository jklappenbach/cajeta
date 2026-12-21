#include "cajeta/xpu/cpu/CpuItemHeadZero.h"

#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/Target/RegisterTargetPassConfigCallback.h"
#include "llvm/Target/TargetMachine.h"

#include <memory>
#include <vector>

namespace cajeta {
namespace xpu {
namespace cpu {

const char* const kItemHeadMarker = "# cajeta-wi-head";

namespace {

/// On x86, at each work-item marker, zeroes every 32-bit general register that is dead there and that this
/// function may write. An AMD core merges a byte write (setcc, and) into the register's old value, so a
/// register a work item only ever writes by the byte chains each item to the one before; a zero idiom at the
/// item's start breaks the chain and costs no execution.
class ItemHeadZero : public llvm::MachineFunctionPass {
public:
    static char ID;
    ItemHeadZero() : llvm::MachineFunctionPass(ID) {}
    llvm::StringRef getPassName() const override { return "cajeta work-item head zeroing"; }

    bool runOnMachineFunction(llvm::MachineFunction& mf) override {
        std::vector<llvm::MachineInstr*> marks;
        for (auto& mbb : mf)
            for (auto& mi : mbb)
                if (mi.isInlineAsm()
                        && llvm::StringRef(mi.getOperand(llvm::InlineAsm::MIOp_AsmString).getSymbolName())
                               == kItemHeadMarker)
                    marks.push_back(&mi);
        if (marks.empty()) return false;
        const llvm::TargetSubtargetInfo& st = mf.getSubtarget();
        const llvm::TargetInstrInfo* tii = st.getInstrInfo();
        const llvm::TargetRegisterInfo* tri = st.getRegisterInfo();
        const llvm::MachineRegisterInfo& mri = mf.getRegInfo();
        unsigned xorOpc = 0;
        for (unsigned i = 0, e = tii->getNumOpcodes(); i < e; ++i)
            if (tii->getName(i) == "XOR32rr") { xorOpc = i; break; }
        const llvm::TargetRegisterClass* gr32 = nullptr;
        for (const llvm::TargetRegisterClass* rc : tri->regclasses())
            if (llvm::StringRef(tri->getRegClassName(rc)) == "GR32") { gr32 = rc; break; }
        llvm::MCRegister flags;
        for (unsigned r = 1, e = tri->getNumRegs(); r < e; ++r)
            if (llvm::StringRef(tri->getName(r)) == "EFLAGS") { flags = llvm::MCRegister(r); break; }
        // A callee-saved register this function did not save is its caller's to keep.
        auto writable = [&](llvm::MCRegister reg) {
            const llvm::MCPhysReg* csr = mri.getCalleeSavedRegs();
            bool calleeSaved = false;
            for (; csr && *csr; ++csr)
                if (tri->regsOverlap(*csr, reg)) { calleeSaved = true; break; }
            if (!calleeSaved) return true;
            for (const llvm::CalleeSavedInfo& ci : mf.getFrameInfo().getCalleeSavedInfo())
                if (tri->regsOverlap(ci.getReg(), reg)) return true;
            return false;
        };
        bool changed = false;
        for (llvm::MachineInstr* mark : marks) {
            llvm::MachineBasicBlock& mbb = *mark->getParent();
            if (xorOpc != 0 && gr32 != nullptr && flags.isValid()) {
                llvm::LivePhysRegs live(*tri);
                live.addLiveOuts(mbb);
                for (auto it = mbb.rbegin(); &*it != mark; ++it) live.stepBackward(*it);
                if (live.available(mri, flags)) {
                    for (llvm::MCPhysReg reg : *gr32) {
                        if (!live.available(mri, reg) || !writable(reg)) continue;
                        llvm::BuildMI(mbb, mark->getIterator(), mark->getDebugLoc(), tii->get(xorOpc), reg)
                            .addReg(reg, llvm::RegState::Undef)
                            .addReg(reg, llvm::RegState::Undef);
                    }
                }
            }
            mark->eraseFromParent();
            changed = true;
        }
        return changed;
    }
};

char ItemHeadZero::ID = 0;

} // namespace

void registerItemHeadZero() {
    static std::unique_ptr<llvm::RegisterTargetPassConfigCallback> reg;
    if (reg) return;
    reg = std::make_unique<llvm::RegisterTargetPassConfigCallback>(
        [](llvm::TargetMachine& tm, llvm::PassManagerBase&, llvm::TargetPassConfig* pc) {
            if (!tm.getTargetTriple().isX86()) return;
            pc->insertPass(&llvm::PrologEpilogCodeInserterID, llvm::IdentifyingPassPtr(new ItemHeadZero()));
        });
}

} // namespace cpu
} // namespace xpu
} // namespace cajeta
