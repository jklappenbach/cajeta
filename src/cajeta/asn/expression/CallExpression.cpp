//
// Postfix call applied to the result of an expression.
//

#include <functional>
#include "CallExpression.h"
#include <cctype>
#include <set>
#include <map>
#include "Identifier.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/type/CajetaArray.h"
#include "cajeta/type/CajetaFunctionType.h"
#include "cajeta/type/StructureProperty.h"
#include "cajeta/type/Scope.h"
#include "cajeta/error/Exception.h"
#include "cajeta/xpu/core/KernelArgTrait.h"
#include "cajeta/xpu/core/KernelManifest.h"

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"

namespace cajeta {

    // Parses the trailing argument list into `args`: an optional label (kept
    // with its trailing ':'), the expression, and the caller-side `#x` flag.
    CallExpression::CallExpression(
        CajetaParser::ExpressionContext* ctx,
        antlr4::Token* token) : Expression(token) { exprKind = ExprKind::Call;
        if (auto* paramList = ctx->parameterList()) {
            for (auto& ctxParameterEntry : paramList->parameterEntry()) {
                MethodCallParameter entry;
                entry.expression = Expression::fromContext(
                    ctxParameterEntry->expression());
                if (ctxParameterEntry->parameterLabel()) {
                    entry.label = ctxParameterEntry->parameterLabel()->getText();
                }
                if (ctxParameterEntry->REFERENCE()) {
                    entry.callerTransferred = true;
                }
                args.push_back(entry);
            }
        }
    }

    namespace {
        std::string stripColon(const std::string& label) {
            if (!label.empty() && label.back() == ':')
                return label.substr(0, label.size() - 1);
            return label;
        }

        std::string trimmed(const std::string& t) {
            std::size_t b = t.find_first_not_of(" \t\r\n");
            std::size_t e = t.find_last_not_of(" \t\r\n");
            return b == std::string::npos ? std::string() : t.substr(b, e - b + 1);
        }

        // Splits `t` at the commas outside any `<...>`.
        std::vector<std::string> splitTopLevel(const std::string& t) {
            std::vector<std::string> out;
            int depth = 0;
            std::string cur;
            for (char c : t) {
                if (c == '<') ++depth;
                if (c == '>') --depth;
                if (c == ',' && depth == 0) { out.push_back(trimmed(cur)); cur.clear(); continue; }
                cur += c;
            }
            if (!trimmed(cur).empty()) out.push_back(trimmed(cur));
            return out;
        }

        // The declared type text of each parameter of a method template, read from its source.
        std::vector<std::string> declaredParamTypes(const MethodPtr& m) {
            const std::string& src = m->getMethodSource();
            const std::string& name = m->getName();
            std::size_t at = 0;
            while ((at = src.find(name, at)) != std::string::npos) {
                std::size_t i = at + name.size();
                while (i < src.size() && std::isspace((unsigned char) src[i])) ++i;
                if (i < src.size() && src[i] == '<') {
                    int depth = 0;
                    for (; i < src.size(); ++i) {
                        if (src[i] == '<') ++depth;
                        else if (src[i] == '>' && --depth == 0) { ++i; break; }
                    }
                    while (i < src.size() && std::isspace((unsigned char) src[i])) ++i;
                }
                if (i < src.size() && src[i] == '(') {
                    // The list's own close: a parameter's annotation may hold parentheses (`@Extent(n * m)`).
                    std::size_t close = std::string::npos;
                    int open = 0;
                    for (std::size_t j = i; j < src.size(); ++j) {
                        if (src[j] == '(') ++open;
                        else if (src[j] == ')' && --open == 0) { close = j; break; }
                    }
                    if (close == std::string::npos) return {};
                    std::vector<std::string> types;
                    for (auto& p : splitTopLevel(src.substr(i + 1, close - i - 1))) {
                        std::string decl = trimmed(p);
                        while (!decl.empty() && decl[0] == '@') {
                            std::size_t end = 1;
                            while (end < decl.size() && (std::isalnum((unsigned char) decl[end]) || decl[end] == '_' || decl[end] == '.'))
                                ++end;
                            if (end < decl.size() && decl[end] == '(') {
                                int inside = 0;
                                for (; end < decl.size(); ++end) {
                                    if (decl[end] == '(') ++inside;
                                    else if (decl[end] == ')' && --inside == 0) { ++end; break; }
                                }
                            }
                            decl = trimmed(decl.substr(end));
                        }
                        if (decl.rfind("final ", 0) == 0) decl = trimmed(decl.substr(6));
                        std::size_t sp = decl.find_last_of(" \t");
                        types.push_back(sp == std::string::npos ? decl : trimmed(decl.substr(0, sp)));
                    }
                    return types;
                }
                at += name.size();
            }
            return {};
        }

        // Binds the method type parameters `tparams` that `text` mentions to the matching parts
        // of the concrete type `actual`. False on a conflicting binding.
        bool bindTypeParams(std::string text, const CajetaTypePtr& actual,
                            const std::set<std::string>& tparams,
                            std::map<std::string, CajetaTypePtr>& bound) {
            text = trimmed(text);
            while (!text.empty() && (text[0] == '#' || text[0] == '^')) text = trimmed(text.substr(1));
            if (!actual || text.empty()) return true;
            if (text.size() > 2 && text.compare(text.size() - 2, 2, "[]") == 0) {
                auto arr = std::dynamic_pointer_cast<CajetaArray>(actual);
                return !arr || bindTypeParams(text.substr(0, text.size() - 2), arr->getElementType(),
                                              tparams, bound);
            }
            if (tparams.count(text)) {
                auto it = bound.find(text);
                if (it != bound.end() && it->second && actual->getQName() && it->second->getQName()
                        && it->second->getQName()->toCanonical() != actual->getQName()->toCanonical())
                    return false;
                bound[text] = actual;
                return true;
            }
            std::size_t open = text.find('<');
            if (open == std::string::npos || text.back() != '>') return true;
            auto cls = std::dynamic_pointer_cast<CajetaClass>(actual);
            if (!cls) return true;
            auto inner = splitTopLevel(text.substr(open + 1, text.size() - open - 2));
            const auto& targs = cls->getTypeArguments();
            if (inner.size() != targs.size()) return true;
            for (std::size_t k = 0; k < inner.size(); ++k)
                if (!bindTypeParams(inner[k], targs[k], tparams, bound)) return false;
            return true;
        }
    }

    // Lowers `kernel.launch(stream, grid:[…], block:[…], sharedBytes:[n])(args)`
    // to the host runtime call __cajeta_xpu_launch(_v3); a callee of function
    // type instead dispatches through the closure ABI. Returns null (void).
    llvm::Value* CallExpression::generateCode(CajetaModulePtr module) {
        if (auto calleeExpr = getCallee()) {
            if (!calleeExpr->getResolvedType()) calleeExpr->resolveTypes(module);
            auto fnType = std::dynamic_pointer_cast<CajetaFunctionType>(
                calleeExpr->getResolvedType());
            if (fnType) {
                llvm::Value* closurePtr = calleeExpr->generateCode(module);
                closurePtr = loadIfLValue(module, closurePtr, calleeExpr);
                return emitClosureCall(module, closurePtr, fnType, args,
                                       resolvedType);
            }
        }

        auto callee = std::dynamic_pointer_cast<MethodCallExpression>(getCallee());
        if (!callee || callee->getMethodCallName() != "launch") {
            throw Exception(
                "general postfix call — only kernel.launch(...)(...) is "
                "supported", "CAJETA_ERROR_NOT_IMPLEMENTED");
        }

        auto* builder = module->getBuilder();
        llvm::LLVMContext& ctx = *module->getLlvmContext();
        llvm::Type* ptrTy = llvm::PointerType::get(ctx, 0);
        llvm::Type* i32Ty = llvm::Type::getInt32Ty(ctx);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(ctx);

        std::string kernelName;
        if (!callee->getChildren().empty()) {
            if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(
                    callee->getChildren()[0])) {
                kernelName = id->getTextValue();
            }
        }
        if (kernelName.empty()) {
            throw Exception("launch receiver is not a kernel name", "XPU-N02");
        }
        std::string registryName = kernelName;
        // Arguments lowered early, for a generic kernel's type inference (a call's
        // type is known only once it is lowered). The argv loop reuses them.
        std::vector<llvm::Value*> preGen(args.size(), nullptr);
        {
            // The receiver must be a @Kernel of the launching class (XPU-N02): a
            // name nothing declares used to lower to a runtime refusal with no
            // diagnostic at compile time.
            bool declared = false;
            auto& sstack = module->getStructureStack();
            CajetaClassPtr launcher = sstack.empty() ? nullptr : sstack.back();
            if (launcher) {
                for (auto& [mkey, m] : launcher->getMethods()) {
                    if (m && m->getName() == kernelName && m->findAnnotation("Kernel")) {
                        declared = true;
                        MethodPtr kernel = m;
                        if (m->isMethodTemplate()) {
                            // A generic kernel is instantiated here for its arguments' types.
                            std::set<std::string> tparams;
                            for (auto& tp : m->getMethodTypeParameters()) tparams.insert(tp.name);
                            std::map<std::string, CajetaTypePtr> bound;
                            auto texts = declaredParamTypes(m);
                            for (std::size_t i = 0; i < texts.size() && i < args.size(); ++i) {
                                auto e = args[i].expression;
                                if (!e) continue;
                                if (!e->getResolvedType()) e->resolveTypes(module);
                                if (!e->getResolvedType())
                                    preGen[i] = loadIfLValue(module, e->generateCode(module), e);
                                if (!bindTypeParams(texts[i], e->getResolvedType(), tparams, bound))
                                    throw Exception("generic kernel '" + kernelName
                                        + "' is launched with conflicting types for one type parameter",
                                        "XPU-N02");
                            }
                            std::vector<CajetaTypePtr> targs;
                            for (auto& tp : m->getMethodTypeParameters()) {
                                auto it = bound.find(tp.name);
                                if (it == bound.end() || !it->second) {
                                    std::string seen;
                                    for (std::size_t i = 0; i < texts.size() && i < args.size(); ++i) {
                                        auto e = args[i].expression;
                                        auto t = e ? e->getResolvedType() : nullptr;
                                        if (i) seen += ", ";
                                        seen += texts[i] + " = " + (t ? t->toCanonical() : std::string("?"));
                                    }
                                    throw Exception("cannot infer type parameter '" + tp.name
                                        + "' of generic kernel '" + kernelName
                                        + "' from its launch arguments (" + seen + ")", "XPU-N02");
                                }
                                targs.push_back(it->second);
                            }
                            kernel = m->instantiateMethodTemplate(targs);
                            // The captured source starts after the modifiers, so the
                            // instantiation takes the template's annotations here.
                            if (!kernel->findAnnotation("Kernel"))
                                for (auto& ann : m->getAnnotationInstances())
                                    kernel->addAnnotationInstance(ann);
                            module->noteXpuKernelInstantiation(kernel);
                        }
                        // An instantiation's kernel registers under its own name.
                        registryName = cajeta::xpu::kernelRegistryName(kernel);
                        break;
                    }
                }
            }
            if (!declared) {
                throw Exception("launch receiver '" + kernelName
                    + "' is not a @Kernel method of "
                    + (launcher && launcher->getQName() ? launcher->getQName()->toCanonical() : std::string("the launching class")),
                    "XPU-N02");
            }
        }

        auto lowerOne = [&](const ExpressionPtr& e) -> llvm::Value* {
            llvm::Value* v = e->generateCode(module);
            v = loadIfLValue(module, v, e);
            if (!v) {
                throw Exception("launch dimension did not lower to a value; it names "
                    "an unknown or non-addressable property", "CAJETA_ERROR_ARG_INVALID");
            }
            if (v->getType() != i32Ty) {
                v = builder->CreateIntCast(v, i32Ty, /*isSigned=*/false);
            }
            return v;
        };
        // Fills out[3] from `[x]`/`[x,y]`/`[x,y,z]` or a bare scalar; absent
        // dims default to 1. Returns false when no dim is given (empty array).
        auto lowerDims = [&](const ExpressionPtr& dimExpr,
                             llvm::Value* out[3]) -> bool {
            std::vector<ExpressionPtr> elems;
            if (auto arr =
                    std::dynamic_pointer_cast<ArrayLiteralExpression>(dimExpr)) {
                elems = arr->getElements();
            } else {
                elems.push_back(dimExpr);
            }
            if (elems.empty()) return false;
            for (unsigned d = 0; d < 3; ++d)
                out[d] = (d < elems.size()) ? lowerOne(elems[d])
                                            : llvm::ConstantInt::get(i32Ty, 1);
            return true;
        };

        llvm::Value* grid[3]  = {nullptr, nullptr, nullptr};
        llvm::Value* block[3] = {nullptr, nullptr, nullptr};
        bool haveGrid = false, haveBlock = false;
        llvm::Value* sharedBytes = nullptr;
        ExpressionPtr streamExpr;
        ExpressionPtr specExpr;
        for (auto& p : callee->getParameters()) {
            std::string label = stripColon(p.label);
            if (label == "grid")  haveGrid  = lowerDims(p.expression, grid);
            else if (label == "block") haveBlock = lowerDims(p.expression, block);
            else if (label == "sharedBytes") {
                llvm::Value* sb[3];
                if (lowerDims(p.expression, sb)) sharedBytes = sb[0];
            }
            else if (label == "spec") specExpr = p.expression;
            else if (label.empty()) streamExpr = p.expression;
        }
        if (!haveGrid || !haveBlock) {
            throw Exception("launch requires grid: and block: dimensions",
                            "XPU-N02");
        }
        if (!sharedBytes) sharedBytes = llvm::ConstantInt::get(i32Ty, 0);

        // Stream `handle` (i64) orders this launch with its async copies; 0 =
        // the default stream. A KernelSubmission in the stream's place carries
        // its policy fields to the scheduler seam (xpu-tile-scheduling §2.1) in
        // a stack CajetaXpuSubmission, and its stream, when it names one.
        llvm::Value* streamHandle = nullptr;
        llvm::Value* subPtr = llvm::ConstantPointerNull::get(ptrTy);
        llvm::Type* f64Ty = llvm::Type::getDoubleTy(ctx);
        llvm::StructType* subTy = llvm::StructType::get(
            ctx, {i32Ty, i32Ty, i32Ty, i32Ty, i64Ty, i64Ty, i64Ty, f64Ty,
                  i64Ty, i64Ty});
        auto streamHandleOf = [&](const std::shared_ptr<CajetaClass>& sklass,
                                  llvm::Value* sv) -> llvm::Value* {
            auto& sprops = sklass->getProperties();
            auto it = sprops.find("handle");
            if (it == sprops.end()) return nullptr;
            unsigned idx = (unsigned) sklass->getFieldLlvmIndex(it->second);
            llvm::Value* hPtr = builder->CreateStructGEP(
                sklass->getLlvmType(), sv, idx, "stream.handle.ptr");
            return builder->CreateLoad(i64Ty, hPtr, "stream.handle");
        };
        if (streamExpr) {
            llvm::Value* sv = streamExpr->generateCode(module);
            sv = loadIfLValue(module, sv, streamExpr);
            if (!streamExpr->getResolvedType()) streamExpr->resolveTypes(module);
            auto sklass = std::dynamic_pointer_cast<CajetaClass>(
                streamExpr->getResolvedType());
            if (sklass && sklass->toCanonical() == "cajeta.xpu.KernelStream") {
                streamHandle = streamHandleOf(sklass, sv);
            } else if (sklass
                       && sklass->toCanonical() == "cajeta.xpu.KernelSubmission") {
                auto& sprops = sklass->getProperties();
                auto field = [&](const char* name, llvm::Type* asTy,
                                 bool isInt) -> llvm::Value* {
                    auto it = sprops.find(name);
                    if (it == sprops.end()) {
                        throw Exception(std::string("KernelSubmission is missing "
                                                    "field ") + name, "XPU-N02");
                    }
                    unsigned idx = (unsigned) sklass->getFieldLlvmIndex(it->second);
                    llvm::Type* fty = it->second->getType()->getLlvmType();
                    llvm::Value* p = builder->CreateStructGEP(
                        sklass->getLlvmType(), sv, idx, std::string("sub.") + name);
                    llvm::Value* v = builder->CreateLoad(fty, p, name);
                    if (isInt && fty != asTy) {
                        v = builder->CreateIntCast(v, asTy, /*isSigned=*/false);
                    }
                    return v;
                };
                llvm::Value* subVal = module->createEntryAlloca(subTy, "xpu.sub");
                auto put = [&](unsigned i, llvm::Value* v) {
                    builder->CreateStore(
                        v, builder->CreateStructGEP(subTy, subVal, i, "xpu.sub.f"));
                };
                put(0, llvm::ConstantInt::get(i32Ty, 1));
                put(1, field("policy", i32Ty, true));
                put(2, field("protectedLaunch", i32Ty, true));
                put(3, field("cuBudget", i32Ty, true));
                put(4, field("earliestNs", i64Ty, true));
                put(5, field("latestNs", i64Ty, true));
                put(6, field("captureId", i64Ty, true));
                put(7, field("energyJoules", f64Ty, false));
                put(8, field("poolHandle", i64Ty, true));
                put(9, field("poolReserve", i64Ty, true));
                subPtr = subVal;
                // The submission's stream, when it names one.
                auto sit = sprops.find("stream");
                auto streamKlass = sit == sprops.end() ? nullptr
                    : std::dynamic_pointer_cast<CajetaClass>(sit->second->getType());
                if (streamKlass) {
                    unsigned sidx = (unsigned) sklass->getFieldLlvmIndex(sit->second);
                    llvm::Value* sp = builder->CreateStructGEP(
                        sklass->getLlvmType(), sv, sidx, "sub.stream.ptr");
                    llvm::Value* sobj = builder->CreateLoad(ptrTy, sp, "sub.stream");
                    llvm::Function* curFn = builder->GetInsertBlock()->getParent();
                    llvm::BasicBlock* haveBB =
                        llvm::BasicBlock::Create(ctx, "sub.stream.have", curFn);
                    llvm::BasicBlock* joinBB =
                        llvm::BasicBlock::Create(ctx, "sub.stream.join", curFn);
                    llvm::BasicBlock* fromBB = builder->GetInsertBlock();
                    builder->CreateCondBr(
                        builder->CreateIsNull(sobj, "sub.stream.null"), joinBB, haveBB);
                    builder->SetInsertPoint(haveBB);
                    llvm::Value* h = streamHandleOf(streamKlass, sobj);
                    if (!h) h = llvm::ConstantInt::get(i64Ty, 0);
                    llvm::BasicBlock* haveEnd = builder->GetInsertBlock();
                    builder->CreateBr(joinBB);
                    builder->SetInsertPoint(joinBB);
                    llvm::PHINode* phi = builder->CreatePHI(i64Ty, 2, "sub.stream.handle");
                    phi->addIncoming(llvm::ConstantInt::get(i64Ty, 0), fromBB);
                    phi->addIncoming(h, haveEnd);
                    streamHandle = phi;
                }
            }
        }
        if (!streamHandle) streamHandle = llvm::ConstantInt::get(i64Ty, 0);

        // argv = [N x ptr]: entry i points to a stack slot holding arg i's value.
        size_t n = args.size();
        llvm::ArrayType* argvTy = llvm::ArrayType::get(ptrTy, n ? n : 1);
        llvm::Value* argv = module->createEntryAlloca(argvTy, "launch.argv");
        // Beside it, each buffer argument's bytes, for the cpu launch's bounds check.
        llvm::ArrayType* lengthsTy = llvm::ArrayType::get(i64Ty, n ? n : 1);
        llvm::Value* lengths = module->createEntryAlloca(lengthsTy, "launch.lengths");

        size_t slotIndex = 0;
        for (size_t i = 0; i < n; ++i) {
            ExpressionPtr argExpr = args[i].expression;
            llvm::Value* v = preGen[i];
            if (!v) v = loadIfLValue(module, argExpr->generateCode(module), argExpr);
            if (!v) {
                throw Exception("launch argument " + std::to_string(i + 1)
                    + " did not lower to a value; it names an unknown or "
                    "non-addressable property", "CAJETA_ERROR_ARG_INVALID");
            }

            if (!argExpr->getResolvedType()) argExpr->resolveTypes(module);
            if (xpu::isFieldlessClassType(argExpr->getResolvedType())) continue;
            auto klass = std::dynamic_pointer_cast<CajetaClass>(
                argExpr->getResolvedType());
            bool isBuffer = klass &&
                klass->toCanonical().rfind("cajeta.xpu.KernelBuffer", 0) == 0;
            bool isTexture = klass &&
                (klass->toCanonical().rfind("cajeta.gfx.Texture2D", 0) == 0 ||
                 klass->toCanonical().rfind("cajeta.gfx.Texture3D", 0) == 0 ||
                 klass->toCanonical().rfind("cajeta.gfx.Texture1D", 0) == 0 ||
                 klass->toCanonical().rfind("cajeta.gfx.TextureCube", 0) == 0);
            // The Texture2D prefix above already matches Texture2DArray; an
            // AccelerationStructure marshals by value (deviceHandle is field 0).
            bool isAccel = xpu::isAccelStructType(argExpr->getResolvedType());

            // A bindless Buffer<T>[] resolves to a CajetaArray of Buffer<T>, so
            // `klass` above is null and the array is tested separately.
            auto arrTy = std::dynamic_pointer_cast<CajetaArray>(
                argExpr->getResolvedType());
            auto bufElemKlass = arrTy ? std::dynamic_pointer_cast<CajetaClass>(
                                            arrTy->getElementType())
                                      : nullptr;
            bool isBufferArray = bufElemKlass &&
                bufElemKlass->toCanonical().rfind("cajeta.xpu.KernelBuffer", 0) == 0;

            // A launch borrows every device-resource arg until the next
            // sync; recording it lets a free or drop before then fire XPU-K02.
            if (isBuffer || isTexture || isAccel || isBufferArray) {
                if (auto id = std::dynamic_pointer_cast<IdentifierExpression>(argExpr)) {
                    if (auto sc = module->getScopeStack().peek()) {
                        sc->recordLaunchBorrow(id->getTextValue());
                    }
                }
            }

            llvm::Value* slot;
            if (isBufferArray) {
                // Descriptor-array slot: [count, h0 … h15, bytes0 … bytes15], the handles
                // and each buffer's bytes filled by an emitted loop. The bytes are what a
                // kernel's bounds checks hold an element's accesses to.
                const unsigned kMaxBindlessBuffers = 16;
                llvm::Type* arrSlotTy =
                    llvm::ArrayType::get(i64Ty, 2 * kMaxBindlessBuffers + 1);
                slot = module->createEntryAlloca(arrSlotTy, "arg.bufarray");
                llvm::Type* headerTy = arrTy->getLlvmType();
                auto& bprops = bufElemKlass->getProperties();
                auto bit = bprops.find("deviceHandle");
                if (bit == bprops.end()) {
                    throw Exception("Buffer is missing deviceHandle field",
                                    "XPU-N02");
                }
                unsigned dhIdx =
                    (unsigned) bufElemKlass->getFieldLlvmIndex(bit->second);
                llvm::Type* bufTy = bufElemKlass->getLlvmType();
                llvm::Value* zero = llvm::ConstantInt::get(i64Ty, 0);
                llvm::Value* sizePtr = builder->CreateStructGEP(
                    headerTy, v, 0, "bufarr.size.ptr");
                llvm::Value* count =
                    builder->CreateLoad(i64Ty, sizePtr, "bufarr.count");
                // slot[0] keeps the real count so the runtime refuses an array over
                // the cap; the store loop is clamped to the fixed-size slot.
                builder->CreateStore(count, builder->CreateInBoundsGEP(
                    arrSlotTy, slot, {zero, zero}, "bufarr.count.slot"));
                {
                    llvm::Value* cap =
                        llvm::ConstantInt::get(i64Ty, kMaxBindlessBuffers);
                    llvm::Value* over =
                        builder->CreateICmpUGT(count, cap, "bufarr.overcap");
                    count = builder->CreateSelect(over, cap, count,
                                                  "bufarr.count.capped");
                }
                llvm::Function* curFn = builder->GetInsertBlock()->getParent();
                llvm::BasicBlock* condBB =
                    llvm::BasicBlock::Create(ctx, "bufarr.cond", curFn);
                llvm::BasicBlock* bodyBB =
                    llvm::BasicBlock::Create(ctx, "bufarr.body", curFn);
                llvm::BasicBlock* endBB =
                    llvm::BasicBlock::Create(ctx, "bufarr.end", curFn);
                llvm::Value* bVar =
                    module->createEntryAlloca(i64Ty, "bufarr.b");
                builder->CreateStore(zero, bVar);
                builder->CreateBr(condBB);
                builder->SetInsertPoint(condBB);
                llvm::Value* bCur = builder->CreateLoad(i64Ty, bVar, "bufarr.b.cur");
                builder->CreateCondBr(
                    builder->CreateICmpULT(bCur, count, "bufarr.more"),
                    bodyBB, endBB);
                builder->SetInsertPoint(bodyBB);
                llvm::Value* elemPtr = builder->CreateInBoundsGEP(
                    headerTy, v,
                    {zero, llvm::ConstantInt::get(
                               llvm::Type::getInt32Ty(ctx),
                               cajeta::CajetaArray::DATA_FIELD_INDEX),
                     bCur},
                    "bufarr.elem.ptr");
                llvm::Value* bufObj =
                    builder->CreateLoad(ptrTy, elemPtr, "bufarr.elem");
                llvm::Value* hPtr = builder->CreateStructGEP(
                    bufTy, bufObj, dhIdx, "bufarr.handle.ptr");
                llvm::Value* handle =
                    builder->CreateLoad(i64Ty, hPtr, "bufarr.handle");
                llvm::Value* oneB = builder->CreateAdd(
                    bCur, llvm::ConstantInt::get(i64Ty, 1), "bufarr.slotidx");
                builder->CreateStore(handle, builder->CreateInBoundsGEP(
                    arrSlotTy, slot, {zero, oneB}, "bufarr.h.slot"));
                {
                    llvm::Value* elemBytes = llvm::ConstantInt::get(i64Ty, INT64_MAX);
                    auto cit = bprops.find("elementCount");
                    llvm::Type* elem = bufElemKlass->getTypeArguments().empty()
                        ? nullptr : bufElemKlass->getTypeArguments()[0]->getLlvmType();
                    if (cit != bprops.end() && elem && elem->isSized()) {
                        llvm::Value* n = builder->CreateLoad(i64Ty, builder->CreateStructGEP(
                            bufTy, bufObj, (unsigned) bufElemKlass->getFieldLlvmIndex(cit->second),
                            "bufarr.count.ptr"), "bufarr.elems");
                        elemBytes = builder->CreateMul(n, llvm::ConstantInt::get(i64Ty,
                            module->getLlvmModule()->getDataLayout().getTypeAllocSize(elem)), "bufarr.bytes");
                    }
                    builder->CreateStore(elemBytes, builder->CreateInBoundsGEP(arrSlotTy, slot,
                        {zero, builder->CreateAdd(oneB, llvm::ConstantInt::get(i64Ty, kMaxBindlessBuffers))},
                        "bufarr.bytes.slot"));
                }
                builder->CreateStore(
                    builder->CreateAdd(bCur,
                                       llvm::ConstantInt::get(i64Ty, 1)),
                    bVar);
                builder->CreateBr(condBB);
                builder->SetInsertPoint(endBB);
            } else if (isBuffer || isTexture) {
                auto& props = klass->getProperties();
                auto it = props.find("deviceHandle");
                if (it == props.end()) {
                    throw Exception("Buffer is missing deviceHandle field",
                                    "XPU-N02");
                }
                unsigned idx = (unsigned) klass->getFieldLlvmIndex(it->second);
                llvm::Value* hPtr = builder->CreateStructGEP(
                    klass->getLlvmType(), v, idx, "buf.handle.ptr");
                llvm::Value* handle =
                    builder->CreateLoad(i64Ty, hPtr, "buf.handle");
                slot = module->createEntryAlloca(i64Ty, "arg.buf");
                builder->CreateStore(handle, slot);
            } else if (klass && (xpu::isPodStructType(klass) ||
                                 xpu::isSamplerType(argExpr->getResolvedType()))) {
                // By-value marshalling for a POD struct or a Sampler: copy the
                // FIELDS only, in declaration order, into a vtable-stripped
                // buffer — the shape the device kernel reads (deviceStructInfo).
                // A piece the class holds has its fields laid flat inside it; one with no fields is left out.
                std::function<void(const CajetaClassPtr&, std::vector<llvm::Type*>&)> podFields =
                        [&](const CajetaClassPtr& k, std::vector<llvm::Type*>& tys) {
                    for (auto& prop : k->getPropertyList()) {
                        if (!prop || prop->isStatic()) continue;
                        CajetaTypePtr ft = prop->getType();
                        if (xpu::isFieldlessClassType(ft)) continue;
                        if (xpu::isHeldPodPieceType(ft)) podFields(std::dynamic_pointer_cast<CajetaClass>(ft), tys);
                        else tys.push_back(ft->getLlvmType());
                    }
                };
                auto podTypeOf = [&](const CajetaClassPtr& k) {
                    std::vector<llvm::Type*> tys;
                    podFields(k, tys);
                    return llvm::StructType::get(ctx, tys);
                };
                unsigned podAt = 0;
                std::function<void(const CajetaClassPtr&, llvm::Value*, llvm::StructType*, llvm::Value*)> copyPod =
                        [&](const CajetaClassPtr& k, llvm::Value* src, llvm::StructType* ty, llvm::Value* dst) {
                    for (auto& prop : k->getPropertyList()) {
                        if (!prop || prop->isStatic()) continue;
                        CajetaTypePtr ft = prop->getType();
                        if (xpu::isFieldlessClassType(ft)) continue;
                        unsigned hostIdx = (unsigned) k->getFieldLlvmIndex(prop);
                        llvm::Value* from = builder->CreateStructGEP(k->getLlvmType(), src, hostIdx, "pod.src");
                        if (xpu::isHeldPodPieceType(ft)) {
                            llvm::Value* held = builder->CreateLoad(ptrTy, from, "pod.held");
                            copyPod(std::dynamic_pointer_cast<CajetaClass>(ft), held, ty, dst);
                            continue;
                        }
                        llvm::Value* to = builder->CreateStructGEP(ty, dst, podAt, "pod.dst");
                        builder->CreateStore(builder->CreateLoad(ty->getElementType(podAt), from, "pod.field"), to);
                        ++podAt;
                    }
                };
                llvm::StructType* podTy = podTypeOf(klass);
                slot = module->createEntryAlloca(podTy, "arg.pod");
                copyPod(klass, v, podTy, slot);
            } else {
                slot = module->createEntryAlloca(v->getType(), "arg.scalar");
                builder->CreateStore(v, slot);
            }

            llvm::Value* bytes = llvm::ConstantInt::get(i64Ty, INT64_MAX);
            if (isBuffer && !klass->getTypeArguments().empty()) {
                auto& props = klass->getProperties();
                auto it = props.find("elementCount");
                llvm::Type* elem = klass->getTypeArguments()[0]->getLlvmType();
                if (it != props.end() && elem && elem->isSized()) {
                    llvm::Value* count = builder->CreateLoad(i64Ty, builder->CreateStructGEP(
                        klass->getLlvmType(), v, (unsigned) klass->getFieldLlvmIndex(it->second), "buf.count.ptr"), "buf.count");
                    bytes = builder->CreateMul(count, llvm::ConstantInt::get(i64Ty,
                        module->getLlvmModule()->getDataLayout().getTypeAllocSize(elem)), "buf.bytes");
                }
            }
            builder->CreateStore(bytes, builder->CreateInBoundsGEP(lengthsTy, lengths,
                {llvm::ConstantInt::get(i64Ty, 0), llvm::ConstantInt::get(i64Ty, slotIndex)}, "length.slot"));
            llvm::Value* gep = builder->CreateInBoundsGEP(
                argvTy, argv,
                {llvm::ConstantInt::get(i64Ty, 0),
                 llvm::ConstantInt::get(i64Ty, slotIndex++)}, "argv.slot");
            builder->CreateStore(slot, gep);
        }

        llvm::Value* argvBase = builder->CreateInBoundsGEP(
            argvTy, argv,
            {llvm::ConstantInt::get(i64Ty, 0),
             llvm::ConstantInt::get(i64Ty, 0)}, "argv.base");
        llvm::Value* nameStr =
            builder->CreateGlobalString(registryName, "xpu.kernel.name");

        // `spec:[v0,v1,…]` lowers to a stack `[N x i32]`, entry i overriding
        // spec slot i; only overrides select __cajeta_xpu_launch_v3.
        std::vector<llvm::Value*> specVals;
        if (specExpr) {
            std::vector<ExpressionPtr> elems;
            if (auto arr = std::dynamic_pointer_cast<ArrayLiteralExpression>(specExpr))
                elems = arr->getElements();
            else
                elems.push_back(specExpr);
            for (auto& e : elems) {
                llvm::Value* v = e->generateCode(module);
                v = loadIfLValue(module, v, e);
                llvm::Type* vt = v->getType();
                if (vt->isFloatingPointTy()) {
                    // A float override travels as its raw 32-bit pattern, not as
                    // a numeric conversion (else 1.5f → 1); the consumer
                    // reinterprets the transport word back to float.
                    if (!vt->isFloatTy())
                        v = builder->CreateFPCast(
                            v, llvm::Type::getFloatTy(ctx), "spec.f2f32");
                    v = builder->CreateBitCast(v, i32Ty, "spec.fbits");
                } else if (vt != i32Ty) {
                    v = builder->CreateIntCast(v, i32Ty, /*isSigned=*/false);
                }
                specVals.push_back(v);
            }
        }

        // After a launch, check the runtime's thread-local refusal record and
        // RAISE if the kernel had no registered device code on the active
        // backend: XpuLaunchException naming kernel + backend, so a route table
        // can fall through rather than compute on a stale buffer (spec 2.1.2 /
        // 2.1.3). A refused launch nobody checks reads as success -- the false
        // confidence this exists to end. Emitted through the reusable
        // compiler-injected-call primitive; Device is always parsed at a launch
        // site (the program imports KernelStream), and the mangled symbol binds
        // on demand through the symbol index.
        auto emitLaunchRefusalCheck = [&]() {
            module->callStdlibStaticVoid("cajeta.xpu.Device", "checkLaunch");
        };

        llvm::Value* specBase = llvm::ConstantPointerNull::get(ptrTy);
        if (!specVals.empty()) {
            llvm::Type* specArrTy =
                llvm::ArrayType::get(i32Ty, specVals.size());
            llvm::Value* specArr =
                module->createEntryAlloca(specArrTy, "xpu.spec");
            for (unsigned i = 0; i < specVals.size(); ++i) {
                llvm::Value* slot = builder->CreateInBoundsGEP(
                    specArrTy, specArr,
                    {llvm::ConstantInt::get(i64Ty, 0),
                     llvm::ConstantInt::get(i64Ty, i)}, "xpu.spec.slot");
                builder->CreateStore(specVals[i], slot);
            }
            specBase = builder->CreateInBoundsGEP(
                specArrTy, specArr,
                {llvm::ConstantInt::get(i64Ty, 0),
                 llvm::ConstantInt::get(i64Ty, 0)}, "xpu.spec.base");
        }

        // Every launch is a submission (xpu-tile-scheduling §2.1, D12):
        // i32 __cajeta_xpu_submit_v1(i8* name, gx,gy,gz, bx,by,bz,
        //   i32 sharedBytes, ptr argv, i64 streamHandle, i32 specCount,
        //   ptr specValues, ptr submission)
        llvm::Function* submitFn =
            module->getRuntimeFunction("__cajeta_xpu_submit_v1");
        if (!submitFn) {
            llvm::FunctionType* ft = llvm::FunctionType::get(
                i32Ty,
                {ptrTy, i32Ty, i32Ty, i32Ty, i32Ty, i32Ty, i32Ty, i32Ty,
                 ptrTy, i64Ty, i32Ty, ptrTy, ptrTy},
                /*vararg=*/false);
            submitFn = llvm::cast<llvm::Function>(
                module->getLlvmModule()
                    ->getOrInsertFunction("__cajeta_xpu_submit_v1", ft)
                    .getCallee());
        }
        if (llvm::Function* note = module->getRuntimeFunction("__cajeta_xpu_note_lengths"))
            builder->CreateCall(note, {argvBase, lengths});
        builder->CreateCall(
            submitFn,
            {nameStr, grid[0], grid[1], grid[2], block[0], block[1],
             block[2], sharedBytes, argvBase, streamHandle,
             llvm::ConstantInt::get(i32Ty, specVals.size()), specBase, subPtr});
        emitLaunchRefusalCheck();
        return nullptr;
    }

} // namespace cajeta
