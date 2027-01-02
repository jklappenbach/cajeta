// KernelManifest — record, JSON codec, occupancy fill, spill warning, registration ctor.

#include "KernelManifest.h"
#include "DeviceProfile.h"
#include "KernelExtent.h"

#include "cajeta/method/Method.h"
#include "cajeta/type/CajetaClass.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include <cstdio>

#ifndef CAJETA_VERSION
#define CAJETA_VERSION "0.0.0-unknown"
#endif

#include <cctype>

namespace cajeta {
namespace xpu {

    std::string KernelManifest::simpleName() const {
        return registryNameOf(kernel);
    }

    // A method instantiation's `<args>` suffix as a symbol: `twiceK<float32>` -> `twiceK_float32`.
    static std::string symbolOfMethodPart(const std::string& part) {
        std::string out;
        for (const char c : part) {
            if (std::isalnum((unsigned char) c) || c == '_') out += c;
            else if (!out.empty() && out.back() != '_') out += '_';
        }
        while (!out.empty() && out.back() == '_') out.pop_back();
        return out;
    }

    // A name past the runtime's tables as its head and a hash of the whole name.
    static std::string fittedName(const std::string& name) {
        constexpr std::size_t limit = 218, head = 200;
        if (name.size() <= limit) return name;
        const auto digest = llvm::SHA256::hash(llvm::ArrayRef<uint8_t>(
            reinterpret_cast<const uint8_t*>(name.data()), name.size()));
        char hex[17];
        for (int i = 0; i < 8; ++i) std::snprintf(hex + 2 * i, 3, "%02x", (unsigned) digest[i]);
        return name.substr(0, head) + "_x" + hex;
    }

    static std::string unfittedRegistryNameOf(const std::string& qualified) {
        // A qualified kernel name ends with its method, so a trailing `>` closes the
        // method's own type arguments.
        if (!qualified.empty() && qualified.back() == '>') {
            int depth = 0;
            std::size_t i = qualified.size();
            while (i-- > 0) {
                if (qualified[i] == '>') ++depth;
                else if (qualified[i] == '<' && --depth == 0) break;
            }
            if (i < qualified.size())
                return symbolOfMethodPart(unfittedRegistryNameOf(qualified.substr(0, i)) + qualified.substr(i));
        }
        const auto open = qualified.find('<');
        const auto dot = qualified.rfind('.');
        if (open == std::string::npos || dot == std::string::npos || dot < open)
            return dot == std::string::npos ? qualified : qualified.substr(dot + 1);
        // `pkg.Tile<4>.fill`: the class's short name, its arguments and the
        // method, joined by '_'. The runtime uses the name as the device entry
        // symbol too, and PTX and AMDGCN accept no '<', ',' or '.' there.
        const auto classDot = qualified.rfind('.', open);
        const std::size_t from = classDot == std::string::npos ? 0 : classDot + 1;
        std::string out;
        for (std::size_t i = from; i < dot; ++i) {
            const char c = qualified[i];
            const bool keep = std::isalnum((unsigned char) c) || c == '_';
            if (keep) out += c;
            else if (!out.empty() && out.back() != '_') out += '_';
        }
        if (out.empty() || out.back() != '_') out += '_';
        return out + qualified.substr(dot + 1);
    }

    std::string registryNameOf(const std::string& qualified) {
        return fittedName(unfittedRegistryNameOf(qualified));
    }

    std::string kernelRegistryName(const MethodPtr& kernel) {
        return registryNameOf(qualifiedKernelName(kernel));
    }

    std::string qualifiedKernelName(const MethodPtr& kernel) {
        if (!kernel) return {};
        std::string name = kernel->getName();
        if (kernel->isMethodTemplateInstantiation()) {
            name += "<";
            const auto& args = kernel->getMethodTypeArguments();
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (i) name += ",";
                name += args[i] && args[i]->getQName() ? args[i]->getQName()->getTypeName() : "?";
            }
            name += ">";
        }
        if (auto parent = kernel->getParent())
            return parent->toCanonical() + "." + name;
        return name;
    }

    void applyAccess(KernelManifest& m, const KernelAccessSummary& access) {
        m.access = access.entries;
        m.restartable = access.restartable;
        m.drainsDevice = access.drainsDevice;
    }

    void applyCost(KernelManifest& m, const MethodPtr& kernel) {
        m.extents.clear();
        {
            auto stated = kernelExtents(kernel);
            auto params = kernel->getParameterList();
            for (size_t i = 0; i < stated.size() && i < params.size(); ++i)
                if (stated[i]) m.extents.push_back({params[i]->getName(), stated[i]->text});
            m.grid = {};
            if (auto grid = kernelGrid(kernel))
                for (unsigned d = 0; d < 3; ++d) m.grid[d] = grid->text[d];
        }
        m.work = deriveKernelCost(kernel, m.waveWidth);
    }

    std::string sha256Hex(const uint8_t* data, std::size_t len) {
        llvm::SHA256 h;
        h.update(llvm::ArrayRef<uint8_t>(data, len));
        std::array<uint8_t, 32> digest = h.final();
        return "sha256:" + llvm::toHex(llvm::ArrayRef<uint8_t>(digest), /*LowerCase=*/true);
    }

    std::string compilerVersionString() { return CAJETA_VERSION; }

    namespace {
        void putU(llvm::json::Object& o, const char* key,
                  const std::optional<unsigned>& v) {
            if (v) o[key] = (int64_t) *v;
        }
        void putS(llvm::json::Object& o, const char* key,
                  const std::optional<std::string>& v) {
            if (v) o[key] = *v;
        }
        std::optional<unsigned> getU(const llvm::json::Object& o, const char* key) {
            if (auto v = o.getInteger(key)) {
                if (*v >= 0) return (unsigned) *v;
            }
            return std::nullopt;
        }
        std::optional<std::string> getS(const llvm::json::Object& o, const char* key) {
            if (auto v = o.getString(key)) return v->str();
            return std::nullopt;
        }
    } // namespace

    std::string toJson(const KernelManifest& m) {
        llvm::json::Object identity;
        identity["kernel"] = m.kernel;
        identity["target"] = m.target;
        identity["codeHash"] = m.codeHash;
        identity["compilerVersion"] = m.compilerVersion;
        identity["xpuAbiVersion"] = (int64_t) m.xpuAbiVersion;
        identity["instrumented"] = m.instrumented;

        llvm::json::Object footprint;
        putU(footprint, "waveWidth", m.waveWidth);
        putU(footprint, "vectorWidth", m.vectorWidth);
        putU(footprint, "vgpr", m.vgpr);
        putU(footprint, "sgpr", m.sgpr);
        putU(footprint, "spillBytes", m.spillBytes);
        putU(footprint, "spillStoreBytes", m.spillStoreBytes);
        putU(footprint, "ldsStaticBytes", m.ldsStaticBytes);
        if (m.ldsLaneMapBytes) {
            llvm::json::Array b;
            for (unsigned v : *m.ldsLaneMapBytes) b.push_back((int64_t) v);
            footprint["ldsLaneMapBytes"] = std::move(b);
        }
        putS(footprint, "ldsDynamicParam", m.ldsDynamicParam);
        putU(footprint, "threadsPerGroup", m.threadsPerGroup);
        if (m.block) {
            llvm::json::Array b;
            for (unsigned v : *m.block) b.push_back((int64_t) v);
            footprint["block"] = std::move(b);
        }
        putU(footprint, "residentGroupsPerCu", m.residentGroupsPerCu);
        if (!m.feasibleBlocks.empty()) {
            llvm::json::Array fb;
            for (unsigned b : m.feasibleBlocks) fb.push_back((int64_t) b);
            footprint["feasibleBlocks"] = std::move(fb);
        }
        putS(footprint, "occupancyLimiter", m.occupancyLimiter);

        llvm::json::Object root;
        root["schemaVersion"] = (int64_t) KernelManifest::kSchemaVersion;
        root["identity"] = std::move(identity);
        root["footprint"] = std::move(footprint);
        llvm::json::Array access;
        for (const KernelAccessEntry& e : m.access) {
            llvm::json::Object o;
            o["param"] = e.param;
            o["kind"] = e.kind;
            o["mode"] = e.mode;
            o["origin"] = e.origin;
            if (e.streaming) o["streaming"] = true;
            access.push_back(std::move(o));
        }
        root["access"] = std::move(access);
        if (!m.extents.empty()) {
            llvm::json::Array extents;
            for (const KernelManifest::Extent& e : m.extents) {
                llvm::json::Object o;
                o["param"] = e.param;
                o["extent"] = e.extent;
                extents.push_back(std::move(o));
            }
            root["extents"] = std::move(extents);
        }
        if (!m.grid[0].empty() || !m.grid[1].empty() || !m.grid[2].empty()) {
            llvm::json::Object grid;
            const char* dims[3] = {"x", "y", "z"};
            for (unsigned d = 0; d < 3; ++d)
                if (!m.grid[d].empty()) grid[dims[d]] = m.grid[d];
            root["grid"] = std::move(grid);
        }
        if (!m.unstated.empty()) {
            llvm::json::Array unstated;
            for (const KernelManifest::Unstated& u : m.unstated) {
                llvm::json::Object o;
                o["param"] = u.param;
                o["checks"] = (int64_t) u.checks;
                unstated.push_back(std::move(o));
            }
            root["unstated"] = std::move(unstated);
        }
        // Always present, so a kernel that should carry an mma and shows an
        // empty list is a visible absence rather than an omitted key.
        llvm::json::Array nativeOps;
        for (const KernelNativeOp& e : m.nativeOps) {
            llvm::json::Object o;
            o["op"] = e.op;
            o["instruction"] = e.instruction;
            o["tier"] = e.native() ? "native" : "software";
            nativeOps.push_back(std::move(o));
        }
        root["nativeOps"] = std::move(nativeOps);
        if (m.work) {
            llvm::json::Object work;
            work["costUnit"] = m.work->costUnit;
            putS(work, "workAxisParam", m.work->workAxisParam);
            work["matrixMacs"] = m.work->matrixMacs;
            work["vectorMacs"] = m.work->vectorMacs;
            work["intOps"] = m.work->intOps;
            llvm::json::Array buffers;
            for (const KernelBufferCost& b : m.work->buffers) {
                llvm::json::Object o;
                o["param"] = b.param;
                o["storedBits"] = (int64_t) b.storedBits;
                o["bytesRead"] = b.bytesRead;
                o["bytesWritten"] = b.bytesWritten;
                buffers.push_back(std::move(o));
            }
            work["buffers"] = std::move(buffers);
            root["work"] = std::move(work);
        }
        root["restartable"] = m.restartable;
        root["drainsDevice"] = m.drainsDevice;
        root["captureSafe"] = m.captureSafe;

        std::string out;
        llvm::raw_string_ostream os(out);
        os << llvm::formatv("{0:2}", llvm::json::Value(std::move(root)));
        os << "\n";
        return out;
    }

    bool fromJson(const std::string& text, KernelManifest& out, std::string* error) {
        auto parsed = llvm::json::parse(text);
        if (!parsed) {
            if (error) *error = "manifest is not JSON: " + llvm::toString(parsed.takeError());
            else llvm::consumeError(parsed.takeError());
            return false;
        }
        const llvm::json::Object* root = parsed->getAsObject();
        if (!root) { if (error) *error = "manifest root is not an object"; return false; }
        auto sv = root->getInteger("schemaVersion");
        if (!sv || *sv != KernelManifest::kSchemaVersion) {
            if (error) *error = "unsupported manifest schemaVersion";
            return false;
        }
        const llvm::json::Object* id = root->getObject("identity");
        if (!id) { if (error) *error = "manifest has no identity"; return false; }
        KernelManifest m;
        m.kernel = id->getString("kernel").value_or("").str();
        m.target = id->getString("target").value_or("").str();
        m.codeHash = id->getString("codeHash").value_or("").str();
        m.compilerVersion = id->getString("compilerVersion").value_or("").str();
        m.xpuAbiVersion = (int) id->getInteger("xpuAbiVersion").value_or(0);
        m.instrumented = id->getBoolean("instrumented").value_or(false);
        if (m.kernel.empty() || m.target.empty() || m.codeHash.empty()) {
            if (error) *error = "manifest identity is incomplete";
            return false;
        }
        if (const llvm::json::Object* fp = root->getObject("footprint")) {
            m.waveWidth = getU(*fp, "waveWidth");
            m.vectorWidth = getU(*fp, "vectorWidth");
            m.vgpr = getU(*fp, "vgpr");
            m.sgpr = getU(*fp, "sgpr");
            m.spillBytes = getU(*fp, "spillBytes");
            m.spillStoreBytes = getU(*fp, "spillStoreBytes");
            m.ldsStaticBytes = getU(*fp, "ldsStaticBytes");
            if (const llvm::json::Array* lb = fp->getArray("ldsLaneMapBytes"); lb && lb->size() == 3) {
                std::array<unsigned, 3> v{};
                for (size_t i = 0; i < 3; i++) v[i] = (unsigned) (*lb)[i].getAsInteger().value_or(0);
                m.ldsLaneMapBytes = v;
            }
            m.ldsDynamicParam = getS(*fp, "ldsDynamicParam");
            m.threadsPerGroup = getU(*fp, "threadsPerGroup");
            if (const llvm::json::Array* b = fp->getArray("block"); b && b->size() == 3) {
                std::array<unsigned, 3> v{};
                bool ok = true;
                for (size_t i = 0; i < 3; i++) {
                    auto n = (*b)[i].getAsInteger();
                    if (!n || *n <= 0) { ok = false; break; }
                    v[i] = (unsigned) *n;
                }
                if (ok) m.block = v;
            }
            m.residentGroupsPerCu = getU(*fp, "residentGroupsPerCu");
            if (const llvm::json::Array* fb = fp->getArray("feasibleBlocks"))
                for (const auto& v : *fb)
                    if (auto n = v.getAsInteger()) m.feasibleBlocks.push_back((unsigned) *n);
            m.occupancyLimiter = getS(*fp, "occupancyLimiter");
        }
        if (const llvm::json::Array* access = root->getArray("access")) {
            for (const auto& v : *access) {
                const llvm::json::Object* o = v.getAsObject();
                if (!o) continue;
                KernelAccessEntry e;
                e.param = o->getString("param").value_or("").str();
                e.kind = o->getString("kind").value_or("").str();
                e.mode = o->getString("mode").value_or("").str();
                e.origin = o->getString("origin").value_or("").str();
                e.streaming = o->getBoolean("streaming").value_or(false);
                m.access.push_back(std::move(e));
            }
        }
        if (const llvm::json::Array* ops = root->getArray("nativeOps")) {
            for (const auto& v : *ops) {
                const llvm::json::Object* o = v.getAsObject();
                if (!o) continue;
                KernelNativeOp e;
                e.op = o->getString("op").value_or("").str();
                e.instruction = o->getString("instruction").value_or("").str();
                if (e.op.empty() || e.instruction.empty()) continue;
                m.nativeOps.push_back(std::move(e));
            }
        }
        if (const llvm::json::Object* w = root->getObject("work")) {
            KernelCost c;
            c.costUnit = w->getString("costUnit").value_or("item").str();
            c.workAxisParam = getS(*w, "workAxisParam");
            c.matrixMacs = w->getString("matrixMacs").value_or("measured").str();
            c.vectorMacs = w->getString("vectorMacs").value_or("measured").str();
            c.intOps = w->getString("intOps").value_or("measured").str();
            if (const llvm::json::Array* bs = w->getArray("buffers")) {
                for (const auto& v : *bs) {
                    const llvm::json::Object* o = v.getAsObject();
                    if (!o) continue;
                    KernelBufferCost b;
                    b.param = o->getString("param").value_or("").str();
                    b.storedBits = getU(*o, "storedBits").value_or(0);
                    b.bytesRead = o->getString("bytesRead").value_or("measured").str();
                    b.bytesWritten = o->getString("bytesWritten").value_or("measured").str();
                    c.buffers.push_back(std::move(b));
                }
            }
            m.work = std::move(c);
        }
        m.restartable = root->getBoolean("restartable").value_or(false);
        m.drainsDevice = root->getBoolean("drainsDevice").value_or(false);
        m.captureSafe = root->getBoolean("captureSafe").value_or(false);
        out = std::move(m);
        return true;
    }

    namespace {
        std::string sanitizedTarget(const KernelManifest& m) {
            std::string target = m.target;
            for (char& c : target)
                if (c == '/' || c == ':' || c == ' ' || c == ',') c = '-';
            return target;
        }
    } // namespace

    std::string manifestFileName(const KernelManifest& m) {
        return m.simpleName() + "." + sanitizedTarget(m) + ".manifest.json";
    }

    std::string manifestArchiveMemberName(const KernelManifest& m) {
        return "xpu/manifests/" + m.kernel + "." + sanitizedTarget(m) + ".manifest.json";
    }

    const char* manifestSectionName(const llvm::Module& host) {
        const llvm::Triple& t = host.getTargetTriple();
        if (t.isOSBinFormatMachO()) return "__DATA,__cajeta_mf";
        if (t.isOSBinFormatCOFF())  return ".cajmf";
        return ".cajeta.manifest";
    }

    void fillOccupancy(KernelManifest& m, const std::string& archName,
                       std::optional<unsigned> pinnedThreads, unsigned clamp) {
        // The pin is the author's declaration (@Occupancy, or a constant launch
        // block), true on any part: record it before the table is consulted, so
        // an arch with no row (every NVIDIA part; the table models AMD residency)
        // still reports the block the artifact was budgeted for. What the table
        // supplies is residency, and THAT stays absent rather than guessed.
        if (pinnedThreads) m.threadsPerGroup = *pinnedThreads;
        DeviceModel model;
        if (!lookupArch(archName, model)) return;   // unknown arch: absent, not guessed
        if (!m.vgpr) return;                          // no footprint: nothing to pack
        const unsigned lds = m.ldsStaticBytes.value_or(0);
        if (pinnedThreads) {
            const unsigned block = *pinnedThreads;
            unsigned waves = occupancy(model, block, *m.vgpr, lds);
            unsigned wavesPerBlock = model.waveSize
                ? (block + model.waveSize - 1) / model.waveSize : 0;
            m.residentGroupsPerCu = wavesPerBlock ? waves / wavesPerBlock : 0;
            m.occupancyLimiter = occupancyLimiterName(model, block, *m.vgpr, lds);
            return;
        }
        m.feasibleBlocks = candidateBlocks(model, *m.vgpr, lds, clamp);
        if (!m.feasibleBlocks.empty())
            m.occupancyLimiter =
                occupancyLimiterName(model, m.feasibleBlocks.front(), *m.vgpr, lds);
    }

    std::string nativeInstructionName(unsigned llvmIntrinsicId) {
        std::string n = llvm::Intrinsic::getBaseName(
                            (llvm::Intrinsic::ID) llvmIntrinsicId).str();
        if (n.rfind("llvm.", 0) == 0) n.erase(0, 5);
        return n;
    }

    // The function attribute the lowering stamps and the emitter reads back:
    // `op=instruction;op=instruction`, one entry per distinct selection.
    static constexpr const char* kNativeOpsAttr = "cajeta-native-ops";

    void recordNativeOp(llvm::Function* fn, const std::string& op,
                        const std::string& instruction) {
        if (!fn || op.empty() || instruction.empty()) return;
        const std::string entry = op + "=" + instruction;
        std::string cur;
        if (fn->hasFnAttribute(kNativeOpsAttr))
            cur = fn->getFnAttribute(kNativeOpsAttr).getValueAsString().str();
        // The same verb selecting the same instruction again (a k-loop, an
        // unrolled tile) is one fact, not two.
        llvm::SmallVector<llvm::StringRef, 8> parts;
        llvm::StringRef(cur).split(parts, ';', -1, /*KeepEmpty=*/false);
        for (llvm::StringRef p : parts)
            if (p == entry) return;
        fn->addFnAttr(kNativeOpsAttr, cur.empty() ? entry : cur + ";" + entry);
    }

    void recordNativeOp(llvm::IRBuilderBase& b, const std::string& op,
                        const std::string& instruction) {
        llvm::BasicBlock* bb = b.GetInsertBlock();
        recordNativeOp(bb ? bb->getParent() : nullptr, op, instruction);
    }

    void applyNativeOps(KernelManifest& m, const llvm::Function* kfn) {
        m.nativeOps.clear();
        if (!kfn || !kfn->hasFnAttribute(kNativeOpsAttr)) return;
        llvm::SmallVector<llvm::StringRef, 8> parts;
        kfn->getFnAttribute(kNativeOpsAttr).getValueAsString()
            .split(parts, ';', -1, /*KeepEmpty=*/false);
        for (llvm::StringRef p : parts) {
            auto eq = p.split('=');
            if (eq.first.empty() || eq.second.empty()) continue;
            m.nativeOps.push_back({eq.first.str(), eq.second.str()});
        }
    }

    bool warnIfSpilling(const KernelManifest& m, uint64_t softwareCoopTileBytes) {
        if (!m.spillBytes || *m.spillBytes == 0) return false;
        // A portable software CooperativeMatrix IS an in-scratch array: the whole
        // Rows*Cols tile, per work-item, indexed by loop variables. When that
        // accounts for the scratch, the generic advice below is not just useless
        // but misleading, and a warning nobody can act on is a warning everybody
        // learns to skip. Name the cause and the only real remedy: a dtype
        // combination the backend has a native config for.
        if (softwareCoopTileBytes > 0 &&
            softwareCoopTileBytes * 2 >= (uint64_t) *m.spillBytes) {
            std::fprintf(stderr,
                         "cajeta: warning: [xpu-kernel-spill] %s on %s: %u bytes "
                         "of scratch per work-item (vgpr=%u). The kernel declares "
                         "%llu bytes of PORTABLE SOFTWARE CooperativeMatrix per "
                         "work-item — the whole Rows*Cols tile, because this "
                         "backend exposes no native config for its dtype — so the "
                         "scratch is the tile, not untuned register pressure. "
                         "Cutting live registers or pinning a smaller block will "
                         "not move it; use a dtype combination the backend "
                         "implements natively (see the [mma-tiering] note)\n",
                         m.kernel.c_str(), m.target.c_str(), *m.spillBytes,
                         m.vgpr.value_or(0),
                         (unsigned long long) softwareCoopTileBytes);
            return true;
        }
        // A stack frame with ZERO spill stores is not register pressure: the
        // backend had no instruction for something and legalized it through
        // memory. Measured 2026-09-19, this was the cause for 31 of the 31
        // kernels then spilling in cajeta-llm — `q4kMatVecKernelIL` paid 64
        // bytes at vgpr=48, with 207 registers of headroom, and the advice
        // below sent a day after live registers that were never the problem.
        // ptxas reports the two numbers separately and we already parse both,
        // so say which one this is. ABSENT is not zero: a backend that reports
        // only one number gets the general wording, not a diagnosis.
        if (m.spillStoreBytes && *m.spillStoreBytes == 0) {
            std::fprintf(stderr,
                         "cajeta: warning: [xpu-kernel-spill] %s on %s: %u bytes "
                         "of scratch per work-item (vgpr=%u), and ptxas reports "
                         "ZERO spill stores — so this is NOT register pressure: "
                         "some construct was legalized through memory by the "
                         "backend. Cutting live registers or pinning a smaller "
                         "block will not move it. Look for a dynamically indexed "
                         "vector or a table the backend has no register form "
                         "for, and fix it in the lowering\n",
                         m.kernel.c_str(), m.target.c_str(), *m.spillBytes,
                         m.vgpr.value_or(0));
            return true;
        }
        std::fprintf(stderr,
                     "cajeta: warning: [xpu-kernel-spill] %s on %s: %u bytes of "
                     "scratch per work-item (vgpr=%u); a spilling kernel is not "
                     "tuned — cut live registers or pin a smaller block\n",
                     m.kernel.c_str(), m.target.c_str(), *m.spillBytes,
                     m.vgpr.value_or(0));
        return true;
    }

    void emitOffTargetRegistration(llvm::Module& host, const std::string& kernelName,
                                   int backendId, bool waveMember) {
        llvm::LLVMContext& ctx = host.getContext();
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::FunctionCallee reg = host.getOrInsertFunction(
            "__cajeta_xpu_register_off_target",
            llvm::FunctionType::get(voidTy, {ptrTy, i32Ty}, false));
        const std::string tag = std::to_string(backendId) + "." + kernelName;
        llvm::Function* ctor = llvm::Function::Create(
            llvm::FunctionType::get(voidTy, false), llvm::GlobalValue::InternalLinkage,
            "__cajeta_xpu_off_target_ctor." + tag, host);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", ctor));
        b.CreateCall(reg, {b.CreateGlobalString(kernelName, "xpu.offtarget." + tag),
                           llvm::ConstantInt::get(
                               i32Ty, backendId | (waveMember ? kOffTargetWaveFlag : 0))});
        b.CreateRetVoid();
        llvm::appendToGlobalCtors(host, ctor, /*priority=*/65535);
    }

    void emitManifestRegistration(
            llvm::Module& host,
            llvm::IRBuilder<llvm::ConstantFolder, llvm::IRBuilderDefaultInserter>& b,
            llvm::Value* nameStr, int backendId, const std::string& arch,
            const KernelManifest& m) {
        llvm::LLVMContext& ctx = host.getContext();
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(ctx);
        llvm::Type* voidTy = llvm::Type::getVoidTy(ctx);
        llvm::PointerType* ptrTy = llvm::PointerType::get(ctx, 0);

        const std::string json = toJson(m);
        std::string tag = m.simpleName() + "." + arch;
        llvm::Constant* init =
            llvm::ConstantDataArray::getString(ctx, json, /*AddNull=*/true);
        auto* gv = new llvm::GlobalVariable(
            host, init->getType(), /*isConstant=*/true,
            llvm::GlobalValue::PrivateLinkage, init, "xpu.manifest." + tag);
        gv->setAlignment(llvm::MaybeAlign(1));
        // §12.4: a NAMED data section, so a tool can find the manifest in the artifact and
        // the runtime reads it from the loaded image; the ctor below keeps it from stripping.
        gv->setSection(manifestSectionName(host));
        llvm::Value* archStr = b.CreateGlobalString(arch, "xpu.march." + tag);

        // void __cajeta_xpu_register_kernel_manifest(i8* name, i32 backend, i8* arch, i8* json, i64 len)
        llvm::FunctionCallee fn = host.getOrInsertFunction(
            "__cajeta_xpu_register_kernel_manifest",
            llvm::FunctionType::get(voidTy, {ptrTy, i32Ty, ptrTy, ptrTy, i64Ty},
                                    false));
        b.CreateCall(fn, {nameStr, llvm::ConstantInt::get(i32Ty, backendId), archStr,
                          gv, llvm::ConstantInt::get(i64Ty, json.size())});
    }

} // namespace xpu
} // namespace cajeta
