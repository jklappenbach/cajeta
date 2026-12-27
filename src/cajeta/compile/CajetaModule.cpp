//
// Created by James Klappenbach on 10/22/22.
//

#include <algorithm>
#include <cstdint>
#include <functional>
#include <utility>
#include "llvm/TargetParser/Triple.h"
#include "../error/Exception.h"
#include "../error/DiagnosticEngine.h"
#include "../xref/XrefIndex.h"

#include "CajetaModule.h"
#include "../logging/CajetaLogger.h"
#include "Compiler.h"
#include "../method/Method.h"
#include "../method/ComponentInjectMethod.h"
#include "../method/ComponentProvideMethod.h"
#include "../method/FactoryProviderMethod.h"
#include "../type/StructureMetadata.h"
#include "../type/CajetaClass.h"
#include "../type/StructureProperty.h"
#include "../runtime/EmbeddedRuntime.h"

#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Support/MemoryBuffer.h"

namespace cajeta {
    thread_local map<string, MethodPtr> CajetaModule::methods;
    thread_local map<string, CajetaModulePtr> CajetaModule::strutureToModule;
    thread_local CajetaModulePtr CajetaModule::activeModule;
    thread_local CajetaModulePtr CajetaModule::currentCodegenModule;
    thread_local CajetaModulePtr CajetaModule::reuseEmitModule;
    thread_local CajetaModulePtr CajetaModule::activeUnitModule;
    thread_local llvm::Module* CajetaModule::currentEmitLlvmModule = nullptr;
    thread_local uint64_t CajetaModule::reuseEpoch = 0;
    thread_local CajetaModulePtr CajetaModule::stdlibModule;
    thread_local std::function<void(const std::string&)> CajetaModule::stdlibImportHook;
    thread_local std::function<bool(const std::string&)> CajetaModule::userMaterializeHook;
    thread_local map<string, CajetaModulePtr> CajetaModule::moduleVariables;
    thread_local vector<CajetaClassPtr> CajetaModule::aspectClasses;
    thread_local vector<CajetaModule::ComponentDescriptorPtr> CajetaModule::componentClasses;
    thread_local vector<CajetaModule::FactoryDescriptorPtr> CajetaModule::factoryClasses;
    thread_local vector<CajetaModule::ScopePublicationPtr> CajetaModule::scopePublications;
    thread_local string CajetaModule::activeProfile = "prod";

    // Builds a module for a synthetic unit named by qName: creates the
    // llvm::Module and pins it to the target's data layout and triple.
    CajetaModule::CajetaModule(llvm::LLVMContext* llvmContext,
        QualifiedNamePtr qName,
        string targetTriple,
        llvm::TargetMachine* targetMachine) {
        this->llvmContext = llvmContext;
        this->targetTriple = targetTriple;
        this->targetMachine = targetMachine;
        this->qName = qName;
        this->archivePath = qName->toCanonical() + CAJETA_IR_EXTENSION;
        llvmModule = new llvm::Module(qName->toCanonical(), *llvmContext);
        llvmModule->setSourceFileName(qName->toCanonical());
        llvmModule->setDataLayout(targetMachine->createDataLayout());
        // LLVM 21 narrowed Module::setTargetTriple to llvm::Triple; 18 / 20
        // take the triple string, which the Triple ctor accepts in both.
#if LLVM_VERSION_MAJOR >= 21
        llvmModule->setTargetTriple(llvm::Triple(targetTriple));
#else
        llvmModule->setTargetTriple(targetTriple);
#endif
    }

    // Builds a module from a source file, deriving package and module name from
    // sourcePath relative to sourceRoot; a path not ending in ".cajeta" errors.
    CajetaModule::CajetaModule(llvm::LLVMContext* llvmContext,
        string sourcePath,
        string sourceRoot,
        string archiveRoot,
        string targetTriple,
        llvm::TargetMachine* targetMachine) {
        this->llvmContext = llvmContext;
        this->sourcePath = sourcePath;
        this->sourceRoot = sourceRoot;
        this->archiveRoot = archiveRoot;
        this->targetTriple = targetTriple;
        this->targetMachine = targetMachine;

        // The extension must match at the TAIL: the FIRST ".cajeta" in the path
        // may belong to a directory, which sends the package math off it.
        const std::string kExt = CAJETA_EXTENSION;
        int suffixIndex = -1;
        if (sourcePath.size() > kExt.size()
            && sourcePath.compare(sourcePath.size() - kExt.size(),
                                  kExt.size(), kExt) == 0) {
            suffixIndex = (int) (sourcePath.size() - kExt.size());
        }
        if (suffixIndex >= 0) {
            // Whether `temp` opens with PATH_SEPARATOR depends on whether the
            // caller's sourceRoot ended in one; normalize so the math does not.
            string temp = sourcePath.substr(sourceRoot.size(), suffixIndex - sourceRoot.size());
#ifdef _WIN32
            // Package derivation keys off PATH_SEPARATOR, and backslash is never
            // a valid Windows filename character, so this is lossless.
            std::replace(temp.begin(), temp.end(), '\\', '/');
#endif
            if (!temp.empty() && temp[0] == PATH_SEPARATOR) {
                temp.erase(0, 1);
            }
            int lastSep = (int) temp.rfind(PATH_SEPARATOR);
            string moduleName = (lastSep < 0)
                ? temp
                : temp.substr(lastSep + 1);
            string packageName = (lastSep < 0)
                ? string()
                : temp.substr(0, lastSep);
            archivePath = string(1, PATH_SEPARATOR) + temp + CAJETA_IR_EXTENSION;
            replace(packageName.begin(), packageName.end(), PATH_SEPARATOR, PACKAGE_SEPARATOR);
            qName = QualifiedName::getOrInsert(moduleName, packageName);

            llvmModule = new llvm::Module(qName->toCanonical(), *llvmContext);
            llvmModule->setSourceFileName(sourcePath);
            llvmModule->setDataLayout(targetMachine->createDataLayout());
#if LLVM_VERSION_MAJOR >= 21
        llvmModule->setTargetTriple(llvm::Triple(targetTriple));
#else
        llvmModule->setTargetTriple(targetTriple);
#endif
        } else {
            cerr << "Error: Module srcPath must reference a code pModule, a file with the correct naming convention";
        }
    }

    // Maps a source path to the machine-independent form embedded in IR:
    // --debug-prefix-map=<from>=<to> when it matches, else sourceRoot-relative.
    std::string CajetaModule::remapSourcePath(const std::string& sourcePath,
                                              const std::string& sourceRoot,
                                              const std::string& debugPrefixMap) {
        auto normalize = [](std::string s) {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        };
        std::string path = normalize(sourcePath);

        if (!debugPrefixMap.empty()) {
            auto eq = debugPrefixMap.find('=');
            if (eq != std::string::npos) {
                std::string from = normalize(debugPrefixMap.substr(0, eq));
                std::string to = debugPrefixMap.substr(eq + 1);
                if (!from.empty() && path.compare(0, from.size(), from) == 0) {
                    return to + path.substr(from.size());
                }
            }
        }

        std::string root = normalize(sourceRoot);
        if (!root.empty() && path.compare(0, root.size(), root) == 0) {
            std::string rel = path.substr(root.size());
            if (!rel.empty() && rel[0] == '/') {
                rel.erase(0, 1);
            }
            return rel;
        }
        return path;
    }

    // Rewrites the llvm module's source_filename through remapSourcePath so the
    // emitted IR carries no machine-specific path.
    void CajetaModule::canonicalizeSourceFileName() {
        if (sourcePath.empty()) {
            return;
        }
        llvmModule->setSourceFileName(
            remapSourcePath(sourcePath, sourceRoot, compilerFlags.debugPrefixMap));
    }

    // Records that `triggering` demanded a template instantiation owned by
    // another module - only those can vanish when its codegen is skipped.
    void CajetaModule::noteCrossModuleInstantiation(
        const CajetaModulePtr& triggering, const CajetaClassPtr& inst) {
        if (!triggering || !inst) {
            return;
        }
        if (inst->getModule() == triggering) {
            return;
        }
        triggering->instantiationObligations.insert(inst->toCanonical());
    }

    // Records a cross-module method instantiation on `triggering`, keyed by
    // getMapKey(false); the `::` in that key marks it as a method obligation.
    void CajetaModule::noteCrossModuleMethodInstantiation(
        const CajetaModulePtr& triggering, const MethodPtr& inst) {
        if (!triggering || !inst) {
            return;
        }
        if (inst->getModule() == triggering) {
            return;
        }
        triggering->instantiationObligations.insert(inst->getMapKey(false));
    }

    // Records that `triggering` read a static field owned by another module,
    // as "<owner canonical>::<field>".
    void CajetaModule::noteCrossModuleStaticFieldRef(
        const CajetaModulePtr& triggering, const CajetaClassPtr& owner,
        const std::string& fieldName) {
        if (!triggering || !owner || fieldName.empty()) {
            return;
        }
        if (owner->getModule() == triggering) {
            return;
        }
        triggering->instantiationObligations.insert(
            owner->toCanonical() + "::" + fieldName);
    }

    // Writes the obligations beside the emitted IR at <archive>.obligations, one
    // per line in sorted order; an empty set removes a stale sidecar instead.
    void CajetaModule::writeObligationsSidecar() const {
        std::string path = archiveRoot + archivePath;
        const std::string irExt = CAJETA_IR_EXTENSION;
        if (path.size() >= irExt.size() &&
            path.compare(path.size() - irExt.size(), irExt.size(), irExt) == 0) {
            path.replace(path.size() - irExt.size(), irExt.size(), ".obligations");
        } else {
            path += ".obligations";
        }
        std::error_code ec;
        if (instantiationObligations.empty()) {
            std::filesystem::remove(path, ec);
            return;
        }
        std::filesystem::create_directories(
            std::filesystem::path(path).parent_path(), ec);
        std::ofstream out(path, std::ios::trunc);
        for (const auto& name : instantiationObligations) {
            out << name << "\n";
        }
    }

    // Writes the obligations to the incremental-cache slot. Unlike the sidecar an
    // empty set still writes an empty file: an absent slot means "never built".
    bool CajetaModule::writeObligationsToSlot() const {
        if (cacheObligationsSlot.empty()) return true;
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(cacheObligationsSlot).parent_path(), ec);
        std::ofstream out(cacheObligationsSlot, std::ios::trunc);
        if (!out) return false;
        for (const auto& name : instantiationObligations) {
            out << name << "\n";
        }
        return static_cast<bool>(out);
    }

    // Writes this module's bitcode to the cache slot through a same-directory
    // temp file renamed over it, so a reader never sees a partial write.
    bool CajetaModule::writeBitcodeToSlot() const {
        if (cacheBcSlot.empty()) return true;
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(cacheBcSlot).parent_path(), ec);
        std::string tmp = cacheBcSlot + ".tmp";
        {
            std::error_code fec;
            llvm::raw_fd_ostream os(tmp, fec);
            if (fec) return false;
            llvm::WriteBitcodeToFile(*llvmModule, os);
            os.close();
            if (os.has_error()) return false;
        }
        std::filesystem::rename(tmp, cacheBcSlot, ec);
        return !ec;
    }

    // Replaces this module's llvm::Module with the bitcode in the cache slot;
    // false when the slot is missing or unparseable, module left untouched.
    bool CajetaModule::loadBitcodeFromSlot() {
        if (cacheBcSlot.empty()) return false;
        auto buf = llvm::MemoryBuffer::getFile(cacheBcSlot);
        if (!buf) return false;
        auto parsed = llvm::parseBitcodeFile((*buf)->getMemBufferRef(),
                                             *llvmContext);
        if (!parsed) {
            cerr << "cajeta: [incremental] failed to parse cached bitcode "
                 << cacheBcSlot << ": "
                 << llvm::toString(parsed.takeError()) << std::endl;
            return false;
        }
        delete llvmModule;
        llvmModule = parsed->release();
        // Every cached llvm handle below points INTO the module just deleted, and
        // codegen still reaches a swapped module, so drop them. The tbaa MDNode*
        // members stay: metadata is owned by the LLVMContext, not the module.
        sourceFileConstants.clear();
        tbaaProvenance.clear();
        return true;
    }

    llvm::IRBuilder<>* CajetaModule::getBuilder() const {
        return builder;
    }

    // Allocates `ty` in the enclosing function's entry block so it runs once on
    // entry however deep the declaration sits. Returns null when there is no
    // builder - a --lint resolve, whose caller wants a slotless field.
    llvm::AllocaInst* CajetaModule::createEntryAlloca(llvm::Type* ty, const std::string& name) {
        if (!builder) return nullptr;
        llvm::BasicBlock* insertBB = builder->GetInsertBlock();
        llvm::Function* fn = insertBB ? insertBB->getParent() : nullptr;
        if (fn) {
            llvm::BasicBlock& entry = fn->getEntryBlock();
            llvm::IRBuilder<> eb(&entry, entry.begin());
            return eb.CreateAlloca(ty, nullptr, name);
        }
        return builder->CreateAlloca(ty, nullptr, name);
    }

    void CajetaModule::addStatementTemp(llvm::Value* obj, llvm::Value* owned) {
        if (!builder || !builder->GetInsertBlock() || !obj) return;
        llvm::Function* dropFn = getRuntimeFunction("__cajeta_class_virtual_drop");
        if (!dropFn) return;
        llvm::PointerType* ptrTy = llvm::PointerType::get(*llvmContext, 0);
        llvm::Constant* nul = llvm::ConstantPointerNull::get(ptrTy);
        llvm::AllocaInst* slot = createEntryAlloca(ptrTy, "stmt.temp");
        llvm::IRBuilder<> eb(slot->getNextNode());
        eb.CreateStore(nul, slot);
        builder->CreateCall(dropFn, {builder->CreateLoad(ptrTy, slot)});
        builder->CreateStore(owned ? builder->CreateSelect(owned, obj, nul) : obj, slot);
        statementTemps.emplace_back(slot, builder->GetInsertBlock()->getParent());
    }

    void CajetaModule::flushStatementTemps(size_t mark, bool keep) {
        if (statementTemps.size() <= mark) return;
        llvm::BasicBlock* bb = builder ? builder->GetInsertBlock() : nullptr;
        if (bb && !bb->hasTerminator()) {
            llvm::Function* fn = bb->getParent();
            llvm::Function* dropFn = getRuntimeFunction("__cajeta_class_virtual_drop");
            llvm::Function* fgFn = getRuntimeFunction("__cajeta_return_flag_get");
            llvm::Function* fsFn = getRuntimeFunction("__cajeta_return_flag_set");
            if (dropFn && fgFn && fsFn) {
                llvm::PointerType* ptrTy = llvm::PointerType::get(*llvmContext, 0);
                llvm::Value* saved = builder->CreateCall(fgFn, {}, "stmt_temp_savefl");
                for (size_t i = statementTemps.size(); i > mark; --i) {
                    auto& [slot, owner] = statementTemps[i - 1];
                    if (owner != fn) continue;
                    builder->CreateCall(dropFn, {builder->CreateLoad(ptrTy, slot)});
                    builder->CreateStore(llvm::ConstantPointerNull::get(ptrTy), slot);
                }
                builder->CreateCall(fsFn, {saved});
            }
        }
        if (!keep) statementTemps.resize(mark);
    }

    // Records the unit's package and checks it against the path the module was
    // built from. A script unit may omit the declaration, so a null ctx is legal.
    void CajetaModule::onPackageDeclaration(CajetaParser::PackageDeclarationContext* ctx) {
        if (ctx == nullptr) return;
        std::vector<CajetaParser::IdentifierContext*> identifiers = ctx->qualifiedName()->identifier();
        auto itr = identifiers.begin();
        string packageName = (*itr)->getText();
        itr++;
        while (itr != identifiers.end()) {
            packageName.append(".");
            packageName.append((*itr)->getText());
            itr++;
        }

        if (qName->getPackageName() != packageName && !scriptUnit) {
            // Under lint the disk path is not authoritative - a staged buffer's
            // temp path cannot match its declared package - so skip the check.
            if (DiagnosticEngine::active()) return;
            string message = "Declared package name " + packageName + " must match the compilation unit path of " +
                qName->getPackageName();
            CajetaLogger::log(ERROR, ctx, sourcePath, "CAJETA_ERROR_PACKAGE_MISMATCH", message);
        }
    }

    bool verifyImport(QualifiedNamePtr qName) {
        return true;
    }

    void CajetaModule::processMetadata(CajetaClassPtr structure) {
        structureMetadata->populate(structure);
    }

    // Registers an import, records its xref edge and runs the lazy-stdlib hook;
    // imports resolve here, not in CajetaType::fromContext, so nothing else does.
    void CajetaModule::onImportDeclaration(CajetaParser::ImportDeclarationContext* ctx) {
        auto qName = QualifiedName::fromContext(ctx->qualifiedName());
        imports[qName->getTypeName()][qName->getPackageName()] = qName;
        // At the LEAF identifier, the name a developer Ctrl-clicks; --emit-xref only.
        if (xref::captureEnabled() && !qName->getTypeName().empty()
                && qName->getTypeName() != "*" && ctx->qualifiedName()) {
            const auto& ids = ctx->qualifiedName()->identifier();
            if (!ids.empty()) {
                if (auto* tok = ids.back()->getStart()) {
                    if (tok->getInputStream()) {
                        if (const std::string* file = xref::internSourceFile(
                                tok->getInputStream()->getSourceName())) {
                            xref::noteTypeReference(qName->toCanonical(), *file,
                                (int) tok->getLine(),
                                (int) tok->getCharPositionInLine());
                        }
                    }
                }
            }
        }
        // An import of an on-demand package (cajeta.math) triggers its prescan.
        if (stdlibImportHook) {
            stdlibImportHook(qName->getPackageName());
        }
    }

    // Registers a declared type. A declaration that yields no CajetaClass (an
    // enum registers its constants elsewhere) hands back an empty `any`.
    void CajetaModule::onStructureDeclaration(std::any any) {
        if (!any.has_value()) return;
        try {
            CajetaClassPtr structure = std::any_cast<CajetaClassPtr>(any);
            if (structure) {
                structures[structure->toCanonical()] = structure;
            }
        } catch (const std::bad_any_cast&) {
            // Not a CajetaClass; nothing to register here.
        }
    }

    // Decides the template bound checks deferred while a type was unparsed, then
    // synthesizes the interface vtables deferred while a class was a placeholder.
    void CajetaModule::completePendingInterfaceVTables() {
        CajetaClass::checkDeferredBounds();
        for (auto& [canon, structure] : structures) {
            auto klass = std::dynamic_pointer_cast<CajetaClass>(structure);
            if (klass && klass->hasPendingIfaceVTables()
                    && !klass->isPlaceholder()) {
                klass->resolveImplementedInterfaces();
                klass->synthesizeInterfaceVTables();
            }
        }
    }

    CajetaTypePtr CajetaModule::getInitializerType() const {
        return initializerType;
    }

    void CajetaModule::setInitializerType(CajetaTypePtr initializerType) {
        this->initializerType = initializerType;
    }

    // Creates a module for sourcePath and registers it by canonical name.
    CajetaModulePtr CajetaModule::create(
        llvm::LLVMContext* llvmContext,
        string sourcePath,
        string sourceRoot,
        string archiveRoot,
        string targetTriple,
        llvm::TargetMachine* targetMachine) {
        CajetaModulePtr result = make_shared<CajetaModule>(llvmContext, sourcePath, sourceRoot, archiveRoot, targetTriple, targetMachine);
        result->structureMetadata = make_shared<StructureMetadata>(result);
        strutureToModule[result->qName->toCanonical()] = result;
        return result;
    }

    // Clears every per-compile registry, the method archive and the module pins.
    void CajetaModule::resetGlobals() {
        strutureToModule.clear();
        moduleVariables.clear();
        methods.clear();
        aspectClasses.clear();
        componentClasses.clear();
        factoryClasses.clear();
        scopePublications.clear();
        activeProfile = "prod";
        Method::getArchive().clear();
        stdlibModule.reset();
        activeModule.reset();
        currentCodegenModule.reset();
    }

    namespace {
        // Snapshot of the module-level registries. Holds the stdlib singleton so a
        // restore re-pins it, and the method archive so forward refs reset with it.
        struct ModuleGlobalsBaseline {
            bool valid = false;
            map<string, MethodPtr> methods;
            map<string, CajetaModulePtr> strutureToModule;
            map<string, CajetaModulePtr> moduleVariables;
            vector<CajetaClassPtr> aspectClasses;
            vector<CajetaModule::ComponentDescriptorPtr> componentClasses;
            vector<CajetaModule::FactoryDescriptorPtr> factoryClasses;
            vector<CajetaModule::ScopePublicationPtr> scopePublications;
            string activeProfile;
            map<string, MethodPtr> methodArchive;
            CajetaModulePtr stdlibModule;
        };
        ModuleGlobalsBaseline g_moduleBaseline;
        // A second slot, taken after the lint server's sibling sweep and restored
        // independently of the pristine baseline on a warm request.
        ModuleGlobalsBaseline g_moduleContextBaseline;

        // Fills `b` from the registries passed in plus the current method archive.
        void captureModuleBaselineInto(
                ModuleGlobalsBaseline& b,
                const map<string, MethodPtr>& methods,
                const map<string, CajetaModulePtr>& strutureToModule,
                const map<string, CajetaModulePtr>& moduleVariables,
                const vector<CajetaClassPtr>& aspectClasses,
                const vector<CajetaModule::ComponentDescriptorPtr>& componentClasses,
                const vector<CajetaModule::FactoryDescriptorPtr>& factoryClasses,
                const vector<CajetaModule::ScopePublicationPtr>& scopePublications,
                const string& activeProfile,
                const CajetaModulePtr& stdlibModule) {
            b.methods = methods;
            b.strutureToModule = strutureToModule;
            b.moduleVariables = moduleVariables;
            b.aspectClasses = aspectClasses;
            b.componentClasses = componentClasses;
            b.factoryClasses = factoryClasses;
            b.scopePublications = scopePublications;
            b.activeProfile = activeProfile;
            b.methodArchive = Method::getArchive();
            b.stdlibModule = stdlibModule;
            b.valid = true;
        }
    }

    // ---- Registry baselines: pristine post-stdlib, and warm lint-server context.
    void CajetaModule::captureBaseline() {
        captureModuleBaselineInto(g_moduleBaseline, methods, strutureToModule,
            moduleVariables, aspectClasses, componentClasses, factoryClasses,
            scopePublications, activeProfile, stdlibModule);
    }

    void CajetaModule::restoreBaseline() {
        if (!g_moduleBaseline.valid) return;
        methods = g_moduleBaseline.methods;
        strutureToModule = g_moduleBaseline.strutureToModule;
        moduleVariables = g_moduleBaseline.moduleVariables;
        aspectClasses = g_moduleBaseline.aspectClasses;
        componentClasses = g_moduleBaseline.componentClasses;
        factoryClasses = g_moduleBaseline.factoryClasses;
        scopePublications = g_moduleBaseline.scopePublications;
        activeProfile = g_moduleBaseline.activeProfile;
        Method::getArchive() = g_moduleBaseline.methodArchive;
        stdlibModule = g_moduleBaseline.stdlibModule;
        activeModule.reset();
        currentCodegenModule.reset();
    }

    void CajetaModule::captureContextBaseline() {
        captureModuleBaselineInto(g_moduleContextBaseline, methods,
            strutureToModule, moduleVariables, aspectClasses, componentClasses,
            factoryClasses, scopePublications, activeProfile, stdlibModule);
    }

    void CajetaModule::restoreContextBaseline() {
        if (!g_moduleContextBaseline.valid) return;
        methods = g_moduleContextBaseline.methods;
        strutureToModule = g_moduleContextBaseline.strutureToModule;
        moduleVariables = g_moduleContextBaseline.moduleVariables;
        aspectClasses = g_moduleContextBaseline.aspectClasses;
        componentClasses = g_moduleContextBaseline.componentClasses;
        factoryClasses = g_moduleContextBaseline.factoryClasses;
        scopePublications = g_moduleContextBaseline.scopePublications;
        activeProfile = g_moduleContextBaseline.activeProfile;
        Method::getArchive() = g_moduleContextBaseline.methodArchive;
        stdlibModule = g_moduleContextBaseline.stdlibModule;
        activeModule.reset();
        currentCodegenModule.reset();
    }

    void CajetaModule::invalidateContextBaseline() {
        g_moduleContextBaseline = ModuleGlobalsBaseline{};
    }

    // Pushes an AdviceMatch onto every method an aspect's pointcut selects, then
    // orders them by @Order. A pointcut that names a registered class is
    // type-based; any other name is a marker annotation.
    void CajetaModule::resolveAdviceMatches() {
        if (aspectClasses.empty()) return;

        auto classifyAdvice =
            [](const MethodPtr& m, AdviceKind& outKind, string& outName) -> bool {
                static const std::pair<const char*, AdviceKind> kinds[] = {
                    { "Before",         AdviceKind::Before },
                    { "After",          AdviceKind::After },
                    { "Around",         AdviceKind::Around },
                    { "AfterReturning", AdviceKind::AfterReturning },
                    { "AfterThrowing",  AdviceKind::AfterThrowing },
                };
                for (auto& [name, kind] : kinds) {
                    if (m->findAnnotation(name)) {
                        outKind = kind;
                        outName = name;
                        return true;
                    }
                }
                return false;
            };

        set<CajetaClassPtr> aspectSet(aspectClasses.begin(), aspectClasses.end());

        auto resolveClassByShortName =
            [](const string& shortName) -> CajetaClassPtr {
                for (auto& [canonical, mod] : strutureToModule) {
                    if (!mod) continue;
                    auto& structs = mod->getStructures();
                    auto it = structs.find(canonical);
                    if (it == structs.end() || !it->second) continue;
                    if (it->second->isAnnotation()) continue;
                    auto qn = it->second->getQName();
                    if (qn && qn->getTypeName() == shortName) {
                        return it->second;
                    }
                }
                return nullptr;
            };

        for (auto& aspect : aspectClasses) {
            if (!aspect) continue;
            for (auto& [methodKey, adviceMethod] : aspect->getMethods()) {
                if (!adviceMethod) continue;
                AdviceKind kind = AdviceKind::Before;
                string adviceAnnotName;
                if (!classifyAdvice(adviceMethod, kind, adviceAnnotName)) {
                    continue;
                }
                auto ann = adviceMethod->findAnnotation(adviceAnnotName);
                if (!ann) continue;
                string pointcutClassName = ann->getClassRef();
                if (pointcutClassName.empty()) {
                    continue;
                }

                CajetaClassPtr pointcutClass = resolveClassByShortName(pointcutClassName);
                PointcutShape shape = pointcutClass
                    ? PointcutShape::Type
                    : PointcutShape::MarkerAnnotation;

                for (auto& [canonical, mod] : strutureToModule) {
                    if (!mod) continue;
                    auto& structs = mod->getStructures();
                    auto it = structs.find(canonical);
                    if (it == structs.end() || !it->second) continue;
                    auto userClass = it->second;
                    if (aspectSet.count(userClass)) continue;

                    for (auto& [umkey, userMethod] : userClass->getMethods()) {
                        if (!userMethod) continue;
                        bool matched = false;
                        if (shape == PointcutShape::MarkerAnnotation) {
                            if (userMethod->findAnnotation(pointcutClassName)) {
                                matched = true;
                            }
                        } else {
                            // A type pointcut selects the class itself and every
                            // descendant: walk supers plus implemented interfaces.
                            if (userClass == pointcutClass) {
                                matched = true;
                            } else {
                                std::vector<CajetaClassPtr> queue;
                                queue.push_back(userClass);
                                std::set<CajetaClassPtr> seen;
                                while (!queue.empty()) {
                                    auto cur = queue.back();
                                    queue.pop_back();
                                    if (!cur || !seen.insert(cur).second) continue;
                                    if (cur == pointcutClass) {
                                        matched = true;
                                        break;
                                    }
                                    for (auto& sup : cur->getSuperClasses()) {
                                        if (sup) queue.push_back(sup);
                                    }
                                    for (auto& iface : cur->getImplementedInterfaces()) {
                                        if (iface) queue.push_back(iface);
                                    }
                                }
                            }
                        }
                        if (matched) {
                            AdviceMatch am;
                            am.aspectClass = aspect;
                            am.adviceMethod = adviceMethod;
                            am.kind = kind;
                            am.shape = shape;
                            userMethod->addAdviceMatch(std::move(am));
                        }
                    }
                }
            }
        }

        // Advice with no @Order sorts last, declaration order preserved by the
        // stable_sort; the emit helpers walk this vector, so it fixes firing order.
        auto readOrder = [](const AdviceMatch& m) -> int64_t {
            if (!m.adviceMethod) return INT64_MAX;
            auto ann = m.adviceMethod->findAnnotation("Order");
            if (!ann) return INT64_MAX;
            auto* arg = ann->findArg("value");
            if (!arg || arg->kind != AnnotationArgKind::Int64) {
                return INT64_MAX;
            }
            return arg->i64Val;
        };
        for (auto& [canonical, mod] : strutureToModule) {
            if (!mod) continue;
            for (auto& [structName, klass] : mod->getStructures()) {
                if (!klass) continue;
                for (auto& [mkey, method] : klass->getMethods()) {
                    if (!method) continue;
                    auto& matches = method->getMutableMatchingAdvice();
                    if (matches.size() < 2) continue;
                    std::stable_sort(matches.begin(), matches.end(),
                        [&](const AdviceMatch& a, const AdviceMatch& b) {
                            return readOrder(a) < readOrder(b);
                        });
                }
            }
        }
    }

    // Adds one publication per @Scope on `structure` or a method it declares. An
    // identical anchor seen again (a second parse) replaces its earlier record.
    void CajetaModule::registerScopePublications(const CajetaClassPtr& structure) {
        if (!structure || !structure->getQName()) return;
        const string owner = structure->getQName()->toCanonical();
        const string pkg = structure->getQName()->getPackageName();
        for (auto& [pname, prop] : structure->getProperties()) {
            if (prop && prop->findAnnotation("Scope")) {
                throw Exception(
                    "@Scope on field '" + prop->getName() + "' of " + owner
                        + ": a scope is published on a method (one activation) "
                          "or a class (one instance)",
                    "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
        }
        auto publish = [&](const AnnotationInstancePtr& ann,
                           ScopePublication::Kind kind,
                           const MethodPtr& method,
                           const string& where) {
            auto p = make_shared<ScopePublication>();
            p->name = ann->getString("value");
            p->package = pkg;
            p->kind = kind;
            p->klass = structure;
            p->method = method;
            p->within = ann->getString("within");
            if (p->name.empty()) {
                throw Exception("@Scope on " + where + " needs a name, as in @Scope(\"Request\")",
                                "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
            if (p->name == "Singleton" || p->name == "Transient"
                    || p->name == "Owner" || p->name == "Call"
                    || p->name.find('.') != string::npos) {
                throw Exception("@Scope on " + where + " publishes \"" + p->name
                                    + "\", a name reserved by the compiler or not a plain name",
                                "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
            for (auto it = scopePublications.begin(); it != scopePublications.end(); ++it) {
                auto& q = *it;
                if (q->name != p->name || q->package != p->package) continue;
                bool sameAnchor = q->klass && q->klass->getQName()
                    && q->klass->getQName()->toCanonical() == owner
                    && q->kind == p->kind
                    && ((!q->method && !p->method)
                        || (q->method && p->method
                            && q->method->getName() == p->method->getName()));
                if (sameAnchor) {
                    scopePublications.erase(it);
                    break;
                }
                // Several anchors may open one scope, if they agree on what it is.
                if (q->kind == p->kind && q->within == p->within) continue;
                throw Exception(
                    "scope " + p->qualified() + " is published on " + where + " and on "
                        + (q->klass ? q->klass->getQName()->toCanonical() : string("?"))
                        + (q->method ? "." + q->method->getName() : string())
                        + (q->kind != p->kind
                               ? ", once as a method scope and once as an instance scope"
                               : ", with different `within` scopes"),
                    "CAJETA_ERROR_DUPLICATE_SCOPE");
            }
            scopePublications.push_back(p);
        };
        if (auto ann = structure->findAnnotation("Scope")) {
            if (structure->isRecordType()) {
                throw Exception(
                    "@Scope on record " + owner
                        + ": a record has no drop to end an instance scope with",
                    "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
            if (structure->isInterface()) {
                throw Exception(
                    "@Scope on interface " + owner
                        + ": an instance scope belongs to a class. Publish on an "
                          "interface method to make each implementation an anchor",
                    "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
            publish(ann, ScopePublication::Kind::Instance, nullptr, "class " + owner);
            // The instance's component table, ended by the class's drop.
            if (!structure->getProperties().count(kScopeTableField)) {
                auto table = make_shared<StructureProperty>(
                    kScopeTableField, CajetaType::of("pointer"),
                    (int) structure->getProperties().size());
                table->addModifier(PRIVATE);
                structure->addProperty(table);
            }
        }
        for (auto& [mkey, m] : structure->getMethods()) {
            if (!m || m->getParent() != structure) continue;
            auto ann = m->findAnnotation("Scope");
            if (!ann) continue;
            if (m->isConstructor()) {
                throw Exception(
                    "@Scope on a constructor of " + owner
                        + ": publish on the class for an instance scope, or on a method",
                    "CAJETA_ERROR_SCOPE_PLACEMENT");
            }
            publish(ann, ScopePublication::Kind::Method, m, owner + "." + m->getName());
        }
    }

    namespace {
        llvm::Constant* linkonceKey(llvm::Module* m, const string& name) {
            if (auto* g = m->getNamedGlobal(name)) return g;
            auto* i8 = llvm::Type::getInt8Ty(m->getContext());
            auto* g = new llvm::GlobalVariable(*m, i8, /*isConstant=*/true,
                llvm::GlobalValue::LinkOnceODRLinkage,
                llvm::ConstantInt::get(i8, 0), name);
            if (llvm::Triple(m->getTargetTriple()).isOSBinFormatCOFF()) {
                g->setComdat(m->getOrInsertComdat(name));
            }
            return g;
        }

        bool sameParameters(const MethodPtr& a, const MethodPtr& b) {
            vector<string> pa, pb;
            for (auto& p : a->getParameterList()) {
                if (p && p->getName() != "this" && p->getType()) pa.push_back(p->getType()->toCanonical());
            }
            for (auto& p : b->getParameterList()) {
                if (p && p->getName() != "this" && p->getType()) pb.push_back(p->getType()->toCanonical());
            }
            return pa == pb;
        }
    }

    llvm::Constant* CajetaModule::scopeKeyGlobal(llvm::Module* m, const string& qualifiedScope) {
        return linkonceKey(m, "__cajeta_scope_key." + qualifiedScope);
    }

    llvm::Constant* CajetaModule::componentKeyGlobal(llvm::Module* m, const string& canonical) {
        return linkonceKey(m, "__cajeta_component_key." + canonical);
    }

    CajetaModule::ScopePublicationPtr CajetaModule::methodScopeOf(const MethodPtr& method) {
        if (!method || method->isConstructor() || !method->getParent()) return nullptr;
        auto publicationOn = [](const MethodPtr& m) -> ScopePublicationPtr {
            for (auto& p : scopePublications) {
                if (p->kind != ScopePublication::Kind::Method || !p->method) continue;
                if (p->method == m) return p;
                if (p->method->getName() == m->getName() && p->klass && m->getParent()
                        && p->klass->getQName() && m->getParent()->getQName()
                        && p->klass->getQName()->toCanonical()
                               == m->getParent()->getQName()->toCanonical()
                        && sameParameters(p->method, m)) {
                    return p;
                }
            }
            return nullptr;
        };
        if (auto own = publicationOn(method)) return own;
        if (method->getModifiers().count(STATIC)) return nullptr;
        vector<CajetaClassPtr> frontier{ method->getParent() };
        set<CajetaClass*> seen;
        for (size_t i = 0; i < frontier.size(); ++i) {
            auto k = frontier[i];
            if (!k || !seen.insert(k.get()).second) continue;
            for (auto& sup : k->getSuperClasses()) frontier.push_back(sup);
            for (auto& iface : k->getImplementedInterfaces()) frontier.push_back(iface);
            if (i == 0) continue;
            for (auto& [mkey, m] : k->getMethods()) {
                if (!m || m->getName() != method->getName() || !sameParameters(m, method)) continue;
                if (auto p = publicationOn(m)) return p;
            }
        }
        return nullptr;
    }

    CajetaModule::ScopePublicationPtr CajetaModule::instanceScopeOf(const MethodPtr& method) {
        if (!method || method->isConstructor() || !method->getParent()) return nullptr;
        if (method->getModifiers().count(STATIC) || method->getModifiers().count(PRIVATE)) {
            return nullptr;
        }
        vector<CajetaClassPtr> frontier{ method->getParent() };
        set<CajetaClass*> seen;
        for (size_t i = 0; i < frontier.size(); ++i) {
            auto k = frontier[i];
            if (!k || !seen.insert(k.get()).second) continue;
            for (auto& p : scopePublications) {
                if (p->kind == ScopePublication::Kind::Instance && p->klass
                        && p->klass->getQName() && k->getQName()
                        && p->klass->getQName()->toCanonical() == k->getQName()->toCanonical()) {
                    return p;
                }
            }
            for (auto& sup : k->getSuperClasses()) frontier.push_back(sup);
        }
        return nullptr;
    }

    CajetaModule::ScopePublicationPtr CajetaModule::resolveScopeName(
            const string& name, const string& use) {
        static const ScopePublicationPtr singleton = [] {
            auto p = make_shared<ScopePublication>();
            p->name = "Singleton";
            return p;
        }();
        static const ScopePublicationPtr transient = [] {
            auto p = make_shared<ScopePublication>();
            p->name = "Transient";
            return p;
        }();
        if (name == "Singleton") return singleton;
        if (name == "Transient") return transient;
        string pkg;
        string shortName = name;
        auto dot = name.rfind('.');
        if (dot != string::npos) {
            pkg = name.substr(0, dot);
            shortName = name.substr(dot + 1);
        }
        vector<ScopePublicationPtr> matches;
        for (auto& p : scopePublications) {
            if (p->name == shortName && (pkg.empty() || p->package == pkg)) {
                matches.push_back(p);
            }
        }
        set<string> packages;
        for (auto& p : matches) packages.insert(p->package);
        if (packages.size() == 1) return matches.front();
        if (matches.empty()) {
            string published = "Singleton, Transient";
            for (auto& p : scopePublications) published += ", " + p->qualified();
            throw Exception(
                use + " names scope \"" + name + "\", which nothing publishes. "
                    "Published: " + published,
                "CAJETA_ERROR_UNKNOWN_SCOPE");
        }
        string both;
        for (auto& pkg : packages) {
            if (!both.empty()) both += " and ";
            both += pkg + "." + shortName;
        }
        throw Exception(
            use + " names scope \"" + name + "\", which is published as " + both
                + ". Qualify it by package",
            "CAJETA_ERROR_AMBIGUOUS_SCOPE");
    }

    // Filters components by active profile, applies @TestComponent overrides,
    // resolves every @Inject site, rejects cycles, then attaches the synthesized
    // __cajeta_inject and factory accessors. Emits no IR itself.
    void CajetaModule::resolveDependencyGraph() {
        for (auto& p : scopePublications) {
            p->withinScope.reset();
            if (p->within.empty()) continue;
            auto outer = resolveScopeName(p->within, "@Scope(\"" + p->qualified() + "\") within");
            if (outer->kind == ScopePublication::Kind::Builtin) {
                throw Exception("@Scope(\"" + p->qualified() + "\") is within \"" + p->within
                                    + "\", which is not a published scope",
                                "CAJETA_ERROR_UNKNOWN_SCOPE");
            }
            p->withinScope = outer;
        }
        if (componentClasses.empty()) return;

        auto profileMatches = [](const ComponentDescriptorPtr& c) {
            if (c->profiles.empty()) return true;
            for (auto& p : c->profiles) {
                if (p == activeProfile) return true;
            }
            return false;
        };

        const bool testMode = (activeProfile == "test");

        vector<ComponentDescriptorPtr> active;
        // A @TestComponent masks every non-test @Component sharing one of its
        // interfaces; with no interface it masks nothing (own concrete type only).
        set<string> testOverriddenInterfaces;
        if (testMode) {
            for (auto& c : componentClasses) {
                if (!c || !c->klass) continue;
                if (!c->isTestComponent) continue;
                if (!profileMatches(c)) continue;
                for (auto& iface : c->klass->getImplementedInterfaces()) {
                    if (iface && iface->getQName()) {
                        testOverriddenInterfaces.insert(iface->getQName()->toCanonical());
                    }
                }
            }
        }
        for (auto& c : componentClasses) {
            if (!c || !c->klass) continue;
            if (!profileMatches(c)) continue;
            if (c->isTestComponent && !testMode) continue;
            if (testMode && !c->isTestComponent) {
                bool masked = false;
                for (auto& iface : c->klass->getImplementedInterfaces()) {
                    if (iface && iface->getQName()
                            && testOverriddenInterfaces.count(
                                   iface->getQName()->toCanonical())) {
                        masked = true;
                        break;
                    }
                }
                if (masked) continue;
            }
            active.push_back(c);
        }
        for (auto& c : active) {
            c->scope.reset();
            if (!c->scopeDeclared) continue;
            const string use = "@Component " + c->klass->getQName()->toCanonical();
            if (c->scopeName == "Owner" || c->scopeName == "Call") {
                throw Exception(use + " declares scope \"" + c->scopeName
                                    + "\", which is relative to an injection site. "
                                      "Write it on @Inject instead",
                                "CAJETA_ERROR_SCOPE_SITE_ONLY");
            }
            c->scope = resolveScopeName(c->scopeName, use);
        }
        // component-scopes §11: a factory method's `@Component(scope = ...)` names
        // its product's scope, resolved against the same publications.
        for (auto& f : factoryClasses) {
            if (!f || !f->klass) continue;
            for (auto& p : f->providers) {
                p.scopePub.reset();
                if (!p.scopeDeclared) continue;
                const string use = "@Component on factory method "
                    + f->klass->getQName()->toCanonical() + "."
                    + (p.method ? p.method->getName() : string("?"));
                if (p.scopeName == "Owner" || p.scopeName == "Call") {
                    throw Exception(use + " declares scope \"" + p.scopeName
                                        + "\", which is relative to an injection site. "
                                          "Write it on @Inject instead",
                                    "CAJETA_ERROR_SCOPE_SITE_ONLY");
                }
                p.scopePub = resolveScopeName(p.scopeName, use);
                if (p.scopePub && p.scopePub->kind != ScopePublication::Kind::Builtin) {
                    p.scope = AllocateMode::Scoped;
                }
            }
        }

        // Keyed by canonical AND short name, so a consumer can write
        // `@Inject Database db;` without the package.
        map<string, vector<ComponentDescriptorPtr>> byCanonical;
        map<string, vector<ComponentDescriptorPtr>> byShort;
        for (auto& c : active) {
            auto qn = c->klass->getQName();
            if (!qn) continue;
            byCanonical[qn->toCanonical()].push_back(c);
            byShort[qn->getTypeName()].push_back(c);
        }

        // Resolves by canonical name, then short name, then by implemented
        // interface. Null when nothing matches or the choice stays ambiguous.
        auto resolveDependency =
            [&](const string& typeName, const string& nameQualifier,
                vector<ComponentDescriptorPtr>& outCandidates) -> ComponentDescriptorPtr {
                vector<ComponentDescriptorPtr> candidates;
                auto itC = byCanonical.find(typeName);
                if (itC != byCanonical.end()) {
                    candidates.insert(candidates.end(),
                        itC->second.begin(), itC->second.end());
                }
                if (candidates.empty()) {
                    auto itS = byShort.find(typeName);
                    if (itS != byShort.end()) {
                        candidates.insert(candidates.end(),
                            itS->second.begin(), itS->second.end());
                    }
                }
                if (candidates.empty()) {
                    for (auto& c : active) {
                        if (!c->klass) continue;
                        for (auto& iface : c->klass->getImplementedInterfaces()) {
                            if (!iface || !iface->getQName()) continue;
                            if (iface->getQName()->toCanonical() == typeName
                                    || iface->getQName()->getTypeName() == typeName) {
                                candidates.push_back(c);
                                break;
                            }
                        }
                    }
                }
                outCandidates = candidates;
                if (candidates.empty()) return nullptr;
                if (!nameQualifier.empty()) {
                    ComponentDescriptorPtr named;
                    for (auto& c : candidates) {
                        if (c->name == nameQualifier) {
                            if (named) return nullptr;
                            named = c;
                        }
                    }
                    return named;
                }
                if (candidates.size() == 1) return candidates.front();
                ComponentDescriptorPtr unqualified;
                for (auto& c : candidates) {
                    if (c->name.empty()) {
                        if (unqualified) return nullptr;
                        unqualified = c;
                    }
                }
                return unqualified;
            };

        // An all-injected provider makes its product type injectable; an assisted
        // one does not - its product needs caller args, so consumers inject the
        // factory itself, an ordinary @Component, and call it.
        set<ComponentDescriptorPtr> activeSet(active.begin(), active.end());
        struct ProviderRef { FactoryDescriptorPtr f; int idx; };
        map<string, vector<ProviderRef>> provByCanonical, provByShort;
        for (auto& f : factoryClasses) {
            if (!f || !f->klass) continue;
            if (f->selfComponent && !activeSet.count(f->selfComponent)) continue;
            for (size_t i = 0; i < f->providers.size(); ++i) {
                auto& p = f->providers[i];
                if (p.hasAssisted) continue;
                if (!p.providedType || !p.providedType->getQName()) continue;
                provByCanonical[p.providedType->getQName()->toCanonical()]
                    .push_back({f, (int)i});
                provByShort[p.providedType->getQName()->getTypeName()]
                    .push_back({f, (int)i});
            }
        }

        // A type may come from a @Component ctor OR an all-injected @Factory
        // provider, never both - that overlap is the ambiguity this flags.
        struct Resolution {
            ComponentDescriptorPtr component;
            FactoryDescriptorPtr factory;
            int providerIdx = -1;
            bool ambiguous = false;
        };
        auto resolveCombined =
            [&](const string& canonical, const string& shortName,
                const string& nameQualifier) -> Resolution {
                Resolution r;
                vector<ComponentDescriptorPtr> compCands;
                ComponentDescriptorPtr comp =
                    resolveDependency(canonical, nameQualifier, compCands);
                if (compCands.empty()) {
                    comp = resolveDependency(shortName, nameQualifier, compCands);
                }
                vector<ProviderRef> provCands;
                auto pit = provByCanonical.find(canonical);
                if (pit != provByCanonical.end()) provCands = pit->second;
                if (provCands.empty()) {
                    auto ps = provByShort.find(shortName);
                    if (ps != provByShort.end()) provCands = ps->second;
                }
                if (!compCands.empty() && !provCands.empty()) {
                    r.ambiguous = true;
                    return r;
                }
                if (!provCands.empty()) {
                    if (provCands.size() > 1) { r.ambiguous = true; return r; }
                    r.factory = provCands[0].f;
                    r.providerIdx = provCands[0].idx;
                    return r;
                }
                r.component = comp;
                if (!comp && !compCands.empty()) r.ambiguous = true;
                return r;
            };

        // Whether every anchor of `inner` is provably entered inside `outer`: by a
        // declared `within` chain, or as a method on a class publishing `outer`.
        std::function<bool(const ScopePublicationPtr&, const ScopePublicationPtr&, int)> within =
            [&](const ScopePublicationPtr& inner, const ScopePublicationPtr& outer, int depth) {
                if (!inner || !outer || depth > 32) return false;
                if (inner->qualified() == outer->qualified()) return true;
                bool any = false;
                for (auto& a : scopePublications) {
                    if (a->name != inner->name || a->package != inner->package) continue;
                    any = true;
                    if (a->withinScope && within(a->withinScope, outer, depth + 1)) continue;
                    bool onAnchorClass = false;
                    if (a->kind == ScopePublication::Kind::Method && a->method
                            && outer->kind == ScopePublication::Kind::Instance) {
                        for (auto& o : scopePublications) {
                            if (o->qualified() != outer->qualified() || !o->klass) continue;
                            vector<CajetaClassPtr> chain{ a->method->getParent() };
                            for (size_t k = 0; k < chain.size() && !onAnchorClass; ++k) {
                                if (!chain[k]) continue;
                                if (chain[k]->getQName()->toCanonical()
                                        == o->klass->getQName()->toCanonical()) {
                                    onAnchorClass = true;
                                }
                                for (auto& s : chain[k]->getSuperClasses()) chain.push_back(s);
                            }
                        }
                    }
                    if (!onAnchorClass) return false;
                }
                return any;
            };
        // A field is filled once, so it may hold only what outlives its holder.
        auto refuseWideningScopes = [&](const string& site, const string& holderName,
                                        const ScopePublicationPtr& hs,
                                        const string& targetName, const string& targetShort,
                                        const ScopePublicationPtr& ts) {
            if (!ts || ts->kind == ScopePublication::Kind::Builtin) return;
            const bool hPublished = hs && hs->kind != ScopePublication::Kind::Builtin;
            if (hPublished && within(hs, ts, 0)) return;
            throw Exception(
                site + " holds " + targetName + " (scope \""
                    + ts->qualified() + "\"), but " + holderName
                    + (hPublished ? " has scope \"" + hs->qualified() + "\", which is not within it"
                                  : string(" can outlive that scope"))
                    + ". Inject Scoped<" + targetShort
                    + "> and call get() where it is needed",
                "CAJETA_ERROR_SCOPE_WIDENING");
        };
        auto refuseWidening = [&](const string& site, const ComponentDescriptorPtr& holder,
                                  const ComponentDescriptorPtr& target) {
            refuseWideningScopes(site, holder->klass->getQName()->toCanonical(), holder->scope,
                                 target->klass->getQName()->toCanonical(),
                                 target->klass->getQName()->getTypeName(), target->scope);
        };
        // Resolved (field -> target) pairs are written back to resolvedFields, so
        // codegen needs no second lookup.
        map<ComponentDescriptorPtr, vector<ComponentDescriptorPtr>> edges;
        for (auto& c : active) {
            edges[c];   // ensure every node is in the graph
            c->resolvedFields.clear();
            for (auto& [pname, prop] : c->klass->getProperties()) {
                if (!prop) continue;
                auto injectAnn = prop->findAnnotation("Inject");
                if (!injectAnn) continue;

                auto fieldType = prop->getType();
                if (!fieldType || !fieldType->getQName()) {
                    throw Exception(
                        "@Inject on field '" + prop->getName()
                            + "' of " + c->klass->getQName()->toCanonical()
                            + " has no resolvable type",
                        "CAJETA_ERROR_MISSING_COMPONENT");
                }
                const string& targetCanonical = fieldType->getQName()->toCanonical();
                const string& targetShort = fieldType->getQName()->getTypeName();
                const string nameQualifier = injectAnn->getString("name");
                bool isOptional = injectAnn->getBool("optional");

                const string site = "@Inject on field '" + prop->getName() + "' of "
                    + c->klass->getQName()->toCanonical();
                if (injectAnn->findArg("allocate")) {
                    string was = injectAnn->getString("allocate");
                    if (was.empty()) was = injectAnn->getClassRef("allocate");
                    const string now = was == "ALLOCATE_TRANSIENT" ? "Transient"
                        : was == "ALLOCATE_OWNER_SCOPE" ? "Owner"
                        : was == "ALLOCATE_CALL_SCOPE" ? "Call" : "Singleton";
                    throw Exception(
                        site + " uses allocate, which scope replaces: write "
                            "@Inject(scope = \"" + now + "\")",
                        "CAJETA_ERROR_ALLOCATE_RETIRED");
                }
                const string siteScope = injectAnn->getString("scope");
                if (siteScope == "Call") {
                    throw Exception(
                        site + " asks for scope \"Call\". A field is filled once, when "
                            "its holder is built, so it has no activation. Publish a scope "
                            "on the method instead",
                        "CAJETA_ERROR_CALL_SCOPE_FIELD");
                }
                AllocateMode allocate = siteScope == "Owner" ? AllocateMode::OwnerScope
                    : siteScope == "Transient" ? AllocateMode::Transient
                    : AllocateMode::Singleton;
                // A component that declares a scope keeps it: the site may repeat it
                // but not change it. An undeclared one still lets the site choose.
                auto settleScope = [&](ResolvedDependency& rd,
                                       const ComponentDescriptorPtr& target) {
                    if (!target) return;
                    const auto& ts = target->scope;
                    const bool published = ts && ts->kind != ScopePublication::Kind::Builtin;
                    if (siteScope.empty()) {
                        rd.allocate = published ? AllocateMode::Scoped
                            : (ts && ts->name == "Transient") ? AllocateMode::Transient
                            : AllocateMode::Singleton;
                        return;
                    }
                    bool agrees;
                    if (siteScope == "Owner") {
                        agrees = !target->scopeDeclared;
                    } else if (siteScope == "Singleton" || siteScope == "Transient") {
                        agrees = !target->scopeDeclared
                            || (!published && ts && ts->name == siteScope);
                    } else {
                        agrees = published && resolveScopeName(siteScope, site) == ts;
                        if (agrees) rd.allocate = AllocateMode::Scoped;
                    }
                    if (!agrees) {
                        const string tname = target->klass->getQName()->toCanonical();
                        throw Exception(
                            site + " asks for scope \"" + siteScope + "\", but " + tname
                                + (target->scopeDeclared
                                       ? " declares scope \"" + ts->qualified() + "\""
                                       : string(" declares no scope, so it is a Singleton")),
                            "CAJETA_ERROR_SCOPE_CONFLICT");
                    }
                };

                // A container-typed site is a multibinding: every active component
                // assignable to the element type, and an empty container when none.
                {
                    auto fc = std::dynamic_pointer_cast<CajetaClass>(fieldType);
                    CajetaClassPtr origin = (fc && fc->isInstantiation())
                        ? fc->getTemplateOrigin() : nullptr;
                    string originName;
                    if (origin && origin->getQName()) {
                        originName = origin->getQName()->toCanonical();
                    } else if (fc && fc->isInstantiation()) {
                        originName = targetCanonical.substr(0, targetCanonical.find('<'));
                    }
                    const vector<CajetaTypePtr> noArgs;
                    const auto& targs = fc ? fc->getTypeArguments() : noArgs;
                    auto kind = ResolvedDependency::MultiKind::None;
                    CajetaTypePtr elemType;
                    if (originName == "cajeta.collection.ArrayList" && targs.size() == 1) {
                        kind = ResolvedDependency::MultiKind::List;
                        elemType = targs[0];
                    } else if (originName == "cajeta.collection.HashMap" && targs.size() == 2
                               && targs[0] && targs[0]->getQName()
                               && (targs[0]->getQName()->toCanonical() == "cajeta.lang.String"
                                   || targs[0]->getQName()->toCanonical() == "String")) {
                        kind = ResolvedDependency::MultiKind::Map;
                        elemType = targs[1];
                    }
                    if (originName == "cajeta.aot.Scoped" && targs.size() == 1) {
                        auto elem = std::dynamic_pointer_cast<CajetaClass>(targs[0]);
                        ComponentDescriptorPtr handled;
                        if (elem && elem->getQName()) {
                            vector<ComponentDescriptorPtr> cands;
                            handled = resolveDependency(elem->getQName()->toCanonical(),
                                                        nameQualifier, cands);
                        }
                        if (!handled) {
                            throw Exception(
                                site + " is a Scoped handle, but no @Component provides "
                                    + (elem && elem->getQName() ? elem->getQName()->toCanonical()
                                                                : string("its type")),
                                "CAJETA_ERROR_MISSING_COMPONENT");
                        }
                        ResolvedDependency rd;
                        rd.field = prop;
                        rd.handle = true;
                        rd.container = fc;
                        rd.target = handled;
                        rd.optional = isOptional;
                        c->resolvedFields.push_back(rd);
                        continue;
                    }
                    if (kind != ResolvedDependency::MultiKind::None) {
                        auto elemClass = std::dynamic_pointer_cast<CajetaClass>(elemType);
                        if (!elemClass || !elemClass->getQName()) {
                            throw Exception(
                                "@Inject on field '" + prop->getName()
                                    + "' of " + c->klass->getQName()->toCanonical()
                                    + " is a multibinding over an element type that is not a class or interface",
                                "CAJETA_ERROR_MISSING_COMPONENT");
                        }
                        const string elemCanonical = elemClass->getQName()->toCanonical();
                        auto assignable = [&](const CajetaClassPtr& k) -> bool {
                            if (!k || !k->getQName()) return false;
                            if (k->getQName()->toCanonical() == elemCanonical) return true;
                            for (auto& iface : k->getImplementedInterfaces()) {
                                if (iface && iface->getQName()
                                        && iface->getQName()->toCanonical() == elemCanonical) {
                                    return true;
                                }
                            }
                            vector<CajetaClassPtr> frontier{ k };
                            size_t cursor = 0;
                            while (cursor < frontier.size()) {
                                auto cur = frontier[cursor++];
                                for (auto& sup : cur->getSuperClasses()) {
                                    if (!sup || !sup->getQName()) continue;
                                    if (sup->getQName()->toCanonical() == elemCanonical) return true;
                                    frontier.push_back(sup);
                                }
                            }
                            return false;
                        };
                        ResolvedDependency rd;
                        rd.field = prop;
                        rd.allocate = allocate;
                        rd.optional = isOptional;
                        rd.multi = kind;
                        rd.container = fc;
                        for (auto& cand : active) {
                            if (cand.get() == c.get()) continue;
                            if (assignable(cand->klass)) rd.members.push_back(cand);
                        }
                        std::sort(rd.members.begin(), rd.members.end(),
                            [](const ComponentDescriptorPtr& a, const ComponentDescriptorPtr& b) {
                                return a->klass->getQName()->toCanonical()
                                    < b->klass->getQName()->toCanonical();
                            });
                        for (auto& m : rd.members) {
                            refuseWidening(site, c, m);
                            edges[c].push_back(m);
                        }
                        c->resolvedFields.push_back(rd);
                        continue;
                    }
                }
                Resolution res =
                    resolveCombined(targetCanonical, targetShort, nameQualifier);
                if (!res.component && !res.factory) {
                    if (res.ambiguous) {
                        throw Exception(
                            "Ambiguous @Inject of " + targetCanonical
                                + " in " + c->klass->getQName()->toCanonical()
                                + " — multiple @Component/@Factory providers (or a "
                                  "name qualifier matching none). Qualify the site.",
                            "CAJETA_ERROR_DI_AMBIGUOUS");
                    }
                    if (isOptional) {
                        ResolvedDependency rd;
                        rd.field = prop;
                        rd.target = nullptr;
                        rd.allocate = allocate;
                        rd.optional = true;
                        c->resolvedFields.push_back(rd);
                        continue;
                    }
                    throw Exception(
                        c->klass->getQName()->toCanonical()
                            + " needs " + targetCanonical
                            + ", but no @Component/@Factory provides " + targetCanonical
                            + " (active profile: " + activeProfile + ")",
                        "CAJETA_ERROR_MISSING_COMPONENT");
                }
                ResolvedDependency rd;
                rd.field = prop;
                rd.allocate = allocate;
                rd.optional = isOptional;
                if (res.factory) {
                    rd.factory = res.factory;
                    rd.providerIdx = res.providerIdx;
                    edges[c].push_back(res.factory->selfComponent);
                    auto& prov = res.factory->providers[res.providerIdx];
                    if (prov.scope == AllocateMode::Scoped && prov.providedType
                            && prov.providedType->getQName()) {
                        refuseWideningScopes(site, c->klass->getQName()->toCanonical(),
                            c->scope, prov.providedType->getQName()->toCanonical(),
                            prov.providedType->getQName()->getTypeName(), prov.scopePub);
                    }
                } else {
                    rd.target = res.component;
                    edges[c].push_back(res.component);
                }
                settleScope(rd, rd.target);
                if (rd.target && rd.allocate == AllocateMode::Scoped) refuseWidening(site, c, rd.target);
                c->resolvedFields.push_back(rd);
            }
        }

        // Provider @Inject params are attributed to the factory's node, so cycles
        // through them are caught below; assisted (unmarked) params are skipped.
        for (auto& f : factoryClasses) {
            if (!f || !f->klass || !f->selfComponent) continue;
            if (!activeSet.count(f->selfComponent)) continue;
            for (auto& p : f->providers) {
                for (auto& fp : p.params) {
                    if (!fp.injected) continue;
                    auto pType = fp.param ? fp.param->getType() : nullptr;
                    if (!pType || !pType->getQName()) {
                        throw Exception(
                            "@Inject factory param '"
                                + (fp.param ? fp.param->getName() : string("?"))
                                + "' of " + f->klass->getQName()->toCanonical()
                                + " has no resolvable type",
                            "CAJETA_ERROR_MISSING_COMPONENT");
                    }
                    Resolution pr = resolveCombined(
                        pType->getQName()->toCanonical(),
                        pType->getQName()->getTypeName(),
                        fp.nameQualifier);
                    if (!pr.component && !pr.factory) {
                        if (pr.ambiguous) {
                            throw Exception(
                                "Ambiguous @Inject param '" + fp.param->getName()
                                    + "' of " + f->klass->getQName()->toCanonical()
                                    + " — multiple @Component/@Factory providers.",
                                "CAJETA_ERROR_DI_AMBIGUOUS");
                        }
                        throw Exception(
                            f->klass->getQName()->toCanonical()
                                + " factory needs "
                                + pType->getQName()->toCanonical()
                                + ", but no @Component/@Factory provides it",
                            "CAJETA_ERROR_MISSING_COMPONENT");
                    }
                    // A scoped product holds its inputs for the activation, so they
                    // must outlive it, as a field must outlive its holder (§11.5).
                    const string paramSite = "@Inject param '" + fp.param->getName() + "' of "
                        + f->klass->getQName()->toCanonical() + "."
                        + (p.method ? p.method->getName() : string("?"));
                    const string productName = (p.providedType && p.providedType->getQName())
                        ? p.providedType->getQName()->toCanonical() : string("?");
                    if (pr.factory) {
                        fp.resolvedFactory = pr.factory;
                        fp.resolvedProviderIdx = pr.providerIdx;
                        edges[f->selfComponent].push_back(pr.factory->selfComponent);
                        auto& dep = pr.factory->providers[pr.providerIdx];
                        if (p.scope == AllocateMode::Scoped && dep.scope == AllocateMode::Scoped
                                && dep.providedType && dep.providedType->getQName()) {
                            refuseWideningScopes(paramSite, productName, p.scopePub,
                                dep.providedType->getQName()->toCanonical(),
                                dep.providedType->getQName()->getTypeName(), dep.scopePub);
                        }
                    } else {
                        fp.resolvedTarget = pr.component;
                        edges[f->selfComponent].push_back(pr.component);
                        if (p.scope == AllocateMode::Scoped && pr.component && pr.component->klass) {
                            refuseWideningScopes(paramSite, productName, p.scopePub,
                                pr.component->klass->getQName()->toCanonical(),
                                pr.component->klass->getQName()->getTypeName(),
                                pr.component->scope);
                        }
                    }
                }
            }
        }

        // Colored DFS: an edge to a GRAY node re-enters an ancestor, i.e. a cycle.
        enum Color { WHITE, GRAY, BLACK };
        map<ComponentDescriptorPtr, Color> color;
        vector<ComponentDescriptorPtr> path;
        std::function<void(const ComponentDescriptorPtr&)> dfs =
            [&](const ComponentDescriptorPtr& node) {
                color[node] = GRAY;
                path.push_back(node);
                for (auto& dep : edges[node]) {
                    auto it = color.find(dep);
                    Color cc = (it == color.end()) ? WHITE : it->second;
                    if (cc == GRAY) {
                        string trace;
                        bool started = false;
                        for (auto& n : path) {
                            if (n == dep) started = true;
                            if (started) {
                                if (!trace.empty()) trace += " -> ";
                                trace += n->klass->getQName()->toCanonical();
                            }
                        }
                        trace += " -> " + dep->klass->getQName()->toCanonical();
                        throw Exception(
                            "Cycle in @Component dependency graph: " + trace,
                            "CAJETA_ERROR_DI_CYCLE");
                    }
                    if (cc == WHITE) dfs(dep);
                }
                color[node] = BLACK;
                path.pop_back();
            };
        for (auto& c : active) {
            if (color.find(c) == color.end()) dfs(c);
        }

        // __cajeta_inject() emits the lazy-singleton pattern at codegen from
        // resolvedFields. It is added to the component's OWN module, so a
        // multi-module graph routes each helper into the right IR module.
        for (auto& c : active) {
            if (!c->klass) continue;
            // Idempotent across repeated Compiler resets in one process.
            bool already = false;
            for (auto& [k, m] : c->klass->getMethods()) {
                if (m && m->getName() == "__cajeta_inject") {
                    already = true;
                    break;
                }
            }
            if (already) continue;
            auto inject = std::make_shared<ComponentInjectMethod>(
                c->klass->getModule(), c->klass, c);
            c->klass->addMethod(inject);
        }
        // A scoped component can also be provided at run time (Components.provide).
        for (auto& c : active) {
            if (!c->klass || !c->scope
                    || c->scope->kind == ScopePublication::Kind::Builtin) {
                continue;
            }
            bool already = false;
            for (auto& [k, m] : c->klass->getMethods()) {
                if (m && m->getName() == "__cajeta_provide") {
                    already = true;
                    break;
                }
            }
            if (already) continue;
            auto provide = std::make_shared<ComponentProvideMethod>(
                c->klass->getModule(), c->klass, c);
            provide->initParameters();
            c->klass->addMethod(provide);
        }

        // One accessor per all-injected provider, synthesized after every
        // __cajeta_inject exists: it calls them for the factory singleton and for
        // the provider's own @Inject params.
        for (auto& f : factoryClasses) {
            if (!f || !f->klass || !f->selfComponent) continue;
            if (!activeSet.count(f->selfComponent)) continue;
            for (size_t i = 0; i < f->providers.size(); ++i) {
                auto& p = f->providers[i];
                if (p.hasAssisted) continue;
                if (p.accessor) continue;
                if (!p.providedType) continue;
                auto acc = std::make_shared<FactoryProviderMethod>(
                    f->klass->getModule(), f->klass, f, (int) i);
                f->klass->addMethod(acc);
                p.accessor = acc;
            }
        }
    }

    // Returns `original` made referenceable from the module the builder is
    // writing into, declaring it there when the call crosses modules.
    llvm::Function* CajetaModule::ensureFunctionVisible(
            llvm::IRBuilder<>* builder,
            llvm::Function* original,
            llvm::FunctionType* fnType) {
        if (!original || !builder) return original;
        llvm::BasicBlock* insertBB = builder->GetInsertBlock();
        if (!insertBB) return original;
        llvm::Function* enclosingFn = insertBB->getParent();
        if (!enclosingFn) return original;
        llvm::Module* callerLm = enclosingFn->getParent();
        if (!callerLm || callerLm == original->getParent()) {
            return original;
        }
        llvm::FunctionCallee callee = callerLm->getOrInsertFunction(
            original->getName(), fnType);
        if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
            return fn;
        }
        // A bitcast-shaped callee means the name resolved to another signature;
        // mangled names embed arg types, so this should be unreachable.
        fprintf(stderr,
            "cajeta: ensureFunctionVisible CROSS-MODULE fallback: %s "
            "(caller module %s, original module %s)\n",
            original->getName().str().c_str(),
            callerLm->getName().str().c_str(),
            original->getParent()->getName().str().c_str());
        return original;
    }

    // Returns `original` declared in targetModule, keyed by its own FunctionType
    // (no builder here, so no caller-side signature to reconcile).
    llvm::Function* CajetaModule::ensureFunctionInModule(
            llvm::Module* targetModule,
            llvm::Function* original) {
        if (!original || !targetModule) return original;
        if (original->getParent() == targetModule) return original;
        llvm::FunctionCallee callee = targetModule->getOrInsertFunction(
            original->getName(), original->getFunctionType());
        if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
            return fn;
        }
        return original;
    }

    // Returns `original` declared in targetModule; the declaration takes the
    // donor's ValueType so the merge step matches it to the definition.
    llvm::Constant* CajetaModule::ensureGlobalInModule(
            llvm::Module* targetModule,
            llvm::GlobalVariable* original) {
        if (!original || !targetModule) return original;
        if (original->getParent() == targetModule) return original;
        return llvm::cast<llvm::GlobalVariable>(targetModule->getOrInsertGlobal(
            original->getName(), original->getValueType()));
    }

    // Builds class prototypes to a fixed point: a class becomes eligible once its
    // parents fill in. Progress is read from isPrototypeBuilt before and after
    // each call, not the return value, which is also true for built classes.
    void CajetaModule::buildPendingPrototypes() {
        bool changed = true;
        while (changed) {
            changed = false;
            // Completing a deferred instantiation can both free new classes and
            // defer more of its own, so it belongs inside the fixpoint.
            if (CajetaClass::drainDeferredInstantiations()) {
                changed = true;
            }
            // A template's `@Instantiate` list is built like any reference.
            // Collected first: instantiating inserts into the map being walked.
            vector<CajetaClassPtr> listing;
            for (auto& [key, type] : CajetaType::getCanonicalMap()) {
                auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
                if (klass && klass->isTemplate() && !klass->isPlaceholder()
                        && klass->findAnnotation("Instantiate"))
                    listing.push_back(klass);
            }
            for (auto& klass : listing) {
                bool before = klass->explicitInstantiationsBuilt();
                klass->instantiateListed();
                if (!before && klass->explicitInstantiationsBuilt()) changed = true;
            }
            for (auto& [key, type] : CajetaType::getCanonicalMap()) {
                auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
                if (!klass) continue;
                if (klass->isPlaceholder()) continue;
                if (klass->isDeclWalkInFlight()) continue;  // mid-declaration (nested materialize) — later sweep
                if (klass->isAnnotation()) continue;
                if (klass->isPrototypeBuilt()) continue;
                if (klass->isTemplate()) continue;          // templates lay out only on instantiate
                klass->tryGeneratePrototype();
                if (klass->isPrototypeBuilt()) {
                    changed = true;
                }
            }
        }
    }

    // Throws if any pre-scanned forward reference was never filled in.
    void CajetaModule::validatePlaceholders() {
        for (auto& [key, type] : CajetaType::getCanonicalMap()) {
            auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
            if (klass && klass->isPlaceholder()) {
                throw Exception(
                    "unresolved forward reference to type '" + key
                        + "' — declared in the archive pre-scan but no "
                          "class declaration was visited that fills it in",
                    "CAJETA_ERROR_UNRESOLVED_PLACEHOLDER");
            }
        }
    }

    // Links the embedded runtime bitcode into this module. Idempotent: the
    // presence of __cajeta_new_array means it is already linked.
    bool CajetaModule::linkRuntime() {
        if (llvmModule->getFunction("__cajeta_new_array") != nullptr) {
            return true;
        }
        llvm::StringRef bcRef(reinterpret_cast<const char*>(cajeta_runtime_bc), cajeta_runtime_bc_len);
        auto buf = llvm::MemoryBuffer::getMemBuffer(bcRef, "cajeta_runtime", /*RequiresNullTerminator=*/false);
        auto parsed = llvm::parseBitcodeFile(buf->getMemBufferRef(), *llvmContext);
        if (!parsed) {
            cerr << "cajeta: failed to parse embedded runtime bitcode: "
                 << llvm::toString(parsed.takeError()) << std::endl;
            return false;
        }
        std::unique_ptr<llvm::Module> rtModule = std::move(*parsed);
        // Match the user module's triple/datalayout or the linker rejects the merge.
        rtModule->setTargetTriple(llvmModule->getTargetTriple());
        rtModule->setDataLayout(llvmModule->getDataLayout());
        if (llvm::Linker::linkModules(*llvmModule, std::move(rtModule))) {
            cerr << "cajeta: Linker::linkModules failed when merging runtime" << std::endl;
            return false;
        }
        return true;
    }

    // Returns the llvm::Module codegen should emit into: this module's own, except
    // on the shared-context reuse path, where a stdlib-template body and its
    // runtime externs must land in the module being emitted.
    llvm::Module* CajetaModule::emitTargetLlvmModule() {
        if (Compiler::getSharedContext() && currentEmitLlvmModule)
            return currentEmitLlvmModule;
        return llvmModule;
    }

    // Returns a decl of runtime function `name` in explicitTarget, or in the module
    // codegen is emitting into. Definitions live only in the stdlib module; when
    // this IS that module, or none exists yet, the runtime links in here instead.
    llvm::Function* CajetaModule::getRuntimeFunction(const std::string& name,
                                                     llvm::Module* explicitTarget) {
        llvm::Module* target = explicitTarget ? explicitTarget : emitTargetLlvmModule();
        auto stdlib = stdlibModule;
        if (!stdlib || stdlib.get() == this) {
            linkRuntime();
            llvm::Function* defFn = llvmModule->getFunction(name);
            if (!defFn) return nullptr;
            return ensureFunctionInModule(target, defFn);
        }
        llvm::Function* defFn = stdlib->getLlvmModule()->getFunction(name);
        if (!defFn) {
            stdlib->linkRuntime();
            defFn = stdlib->getLlvmModule()->getFunction(name);
            if (!defFn) return nullptr;
        }
        return ensureFunctionInModule(target, defFn);
    }

    llvm::CallInst* CajetaModule::callStdlibStaticVoid(
            const std::string& fqClassName, const std::string& methodName) {
        CajetaTypePtr ty = CajetaType::of(fqClassName);
        auto klass = std::dynamic_pointer_cast<CajetaClass>(ty);
        MethodPtr found;
        if (klass) {
            for (auto& m : klass->getMethodList()) {
                if (m && m->getName() == methodName) { found = m; break; }
            }
        }
        if (!found) {
            throw Exception(
                fqClassName + "." + methodName + "() not found for a "
                "compiler-injected call; its stdlib package is not loaded",
                "CAJETA-STDLIB-CALL-MISSING");
        }
        // Declared into the module the builder is inserting into, and bound on
        // demand through the symbol index (the same path Device.kernelAvailable
        // and friends resolve by). No args, void return: extend when a caller
        // needs otherwise.
        llvm::Module* target = emitTargetLlvmModule();
        llvm::FunctionType* ft =
            llvm::FunctionType::get(llvm::Type::getVoidTy(*llvmContext), false);
        llvm::FunctionCallee fn =
            target->getOrInsertFunction(found->getLlvmSymbolName(), ft);
        return getBuilder()->CreateCall(fn);
    }

    // Interns `rawPath` as a private constant string and returns a ptr to it. The
    // path is remapped before the cache lookup, so the constant and its dedup key
    // are both the machine-independent form.
    llvm::Constant* CajetaModule::getOrCreateSourceFileConstant(const std::string& rawPath) {
        const std::string path =
            remapSourcePath(rawPath, sourceRoot, compilerFlags.debugPrefixMap);
        auto it = sourceFileConstants.find(path);
        if (it != sourceFileConstants.end()) return it->second;

        // Built through plain LLVM APIs, not CreateGlobalStringPtr: this is called
        // from codegen contexts that have no active IRBuilder.
        auto& ctx = *llvmContext;
        llvm::Constant* strConst = llvm::ConstantDataArray::getString(ctx, path, /*AddNull=*/true);
        std::string globalName = ".cajeta.src." + std::to_string(sourceFileConstants.size());
        auto* gv = new llvm::GlobalVariable(
            *llvmModule, strConst->getType(), /*isConstant=*/true,
            llvm::GlobalValue::PrivateLinkage, strConst, globalName);
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        llvm::Constant* ptr = llvm::ConstantExpr::getBitCast(
            gv, llvm::PointerType::get(ctx, 0));
        sourceFileConstants[path] = ptr;
        return ptr;
    }

    // ── TBAA ───────────────────────────────────────────────────────────────
    // Creates this module's TBAA type and tag nodes once.
    void CajetaModule::ensureTbaaNodes() {
        if (tbaaCharType) {
            return;
        }
        llvm::MDBuilder mdb(*llvmContext);
        llvm::MDNode* root = mdb.createTBAARoot("Cajeta TBAA");
        // Field and array-element descend from omnipotent char as SIBLINGS, so a
        // field access and an element access never alias each other.
        tbaaCharType = mdb.createTBAAScalarTypeNode("omnipotent char", root);
        tbaaFieldType = mdb.createTBAAScalarTypeNode("cajeta field", tbaaCharType);
        tbaaArrayElemType =
            mdb.createTBAAScalarTypeNode("cajeta array element", tbaaCharType);
        tbaaFieldTag = mdb.createTBAAStructTagNode(tbaaFieldType, tbaaFieldType, 0);
        tbaaArrayElemTag =
            mdb.createTBAAStructTagNode(tbaaArrayElemType, tbaaArrayElemType, 0);
        tbaaCharTag = mdb.createTBAAStructTagNode(tbaaCharType, tbaaCharType, 0);
        llvm::MDNode* count = mdb.createTBAAScalarTypeNode("cajeta array count", root);
        tbaaArrayCountTag = mdb.createTBAAStructTagNode(count, count, 0);
    }

    llvm::Value* CajetaModule::loadArrayCount(llvm::Value* header) {
        auto* b = getBuilder();
        llvm::LoadInst* word = b->CreateLoad(b->getInt64Ty(), header, "array_count_word");
        if (!std::getenv("CAJETA_TBAA_DISABLE")) {
            ensureTbaaNodes();
            word->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArrayCountTag);
        }
        return b->CreateAnd(word, b->getInt64(0x7FFFFFFFFFFFFFFFULL), "array_count");
    }

    void CajetaModule::recordTbaaProvenance(llvm::Value* ptr, TbaaKind kind) {
        if (ptr && kind != TbaaKind::None) {
            tbaaProvenance[ptr] = kind;
        }
    }

    // Tags every load/store whose pointer has recorded provenance and no tag yet.
    void CajetaModule::applyTbaaTags() {
        // Kill switch for A-B attribution: CAJETA_TBAA_DISABLE=1 emits no TBAA.
        if (tbaaProvenance.empty() || std::getenv("CAJETA_TBAA_DISABLE")) {
            return;
        }
        ensureTbaaNodes();
        for (llvm::Function& f : *llvmModule) {
            if (f.isDeclaration()) {
                continue;
            }
            for (llvm::BasicBlock& bb : f) {
                for (llvm::Instruction& inst : bb) {
                    llvm::Value* ptr = nullptr;
                    if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                        ptr = ld->getPointerOperand();
                    } else if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                        ptr = st->getPointerOperand();
                    } else {
                        continue;
                    }
                    if (inst.getMetadata(llvm::LLVMContext::MD_tbaa)) {
                        continue;
                    }
                    auto it = tbaaProvenance.find(ptr->stripPointerCasts());
                    if (it == tbaaProvenance.end()) {
                        continue;
                    }
                    llvm::MDNode* tag = nullptr;
                    switch (it->second) {
                        case TbaaKind::Field:     tag = tbaaFieldTag; break;
                        case TbaaKind::ArrayElem: tag = tbaaArrayElemTag; break;
                        case TbaaKind::Char:      tag = tbaaCharTag; break;
                        default: break;
                    }
                    if (tag) {
                        inst.setMetadata(llvm::LLVMContext::MD_tbaa, tag);
                    }
                }
            }
        }
    }
}
