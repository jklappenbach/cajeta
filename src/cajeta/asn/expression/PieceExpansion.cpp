// A lambda or a piece literal written as the argument of a pattern's static method becomes a
// piece class made in place (kernel-patterns spec 16.8 to 16.22). The pattern names its piece's
// functions with a @Shape interface as the bound of its piece parameter.

#include "MethodCallExpression.h"

#include <list>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "Expression.h"
#include "Identifier.h"
#include "LiteralExpression.h"
#include "cajeta/compile/CajetaLlvmVisitor.h"
#include "cajeta/compile/CajetaModule.h"
#include "cajeta/compile/ScriptUnitSynthesis.h"
#include "cajeta/error/Exception.h"
#include "cajeta/method/Method.h"
#include "cajeta/synth/SourceSynthesisParse.h"
#include "cajeta/type/CajetaArray.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/type/CajetaFunctionType.h"
#include "cajeta/type/QualifiedName.h"
#include "cajeta/type/Scope.h"
#include "cajeta/xref/XrefIndex.h"

namespace cajeta {

namespace {

    // One function a shape names: `body` is its default as written, "" when it has none.
    struct ShapeFunction {
        std::string name;
        std::string returnType;
        std::vector<std::string> paramTypes;
        std::vector<std::string> paramNames;
        std::string body;
    };

    // A `@Shape` interface as read from its source.
    struct Shape {
        std::string name;
        std::vector<std::string> typeParams;
        std::vector<ShapeFunction> functions;
    };

    // What a pattern's static method says of the argument at one position: the piece parameter it
    // binds and that parameter's shape.
    struct PieceSlot {
        std::size_t classParam = 0;
        CajetaClassPtr shapeClass;
        std::vector<std::string> shapeArgs;
    };

    std::string spanText(antlr4::ParserRuleContext* ctx) {
        if (!ctx || !ctx->getStart() || !ctx->getStop() || !ctx->getStart()->getInputStream()) return "";
        return ctx->getStart()->getInputStream()->getText(
            antlr4::misc::Interval(ctx->getStart()->getStartIndex(), ctx->getStop()->getStopIndex()));
    }

    std::string simpleName(const CajetaClassPtr& c) {
        CajetaClassPtr origin = c->getTemplateOrigin();
        return (origin ? origin : c)->getQName()->getTypeName();
    }

    // `Name<a, b>` split into its name and its top-level arguments.
    void splitTypeText(const std::string& text, std::string& name, std::vector<std::string>& args) {
        std::size_t lt = text.find('<');
        name = text.substr(0, lt);
        if (lt == std::string::npos) return;
        int depth = 0;
        std::string cur;
        for (std::size_t i = lt + 1; i + 1 < text.size(); ++i) {
            char c = text[i];
            if (c == '<') ++depth;
            if (c == '>') --depth;
            if (c == ',' && depth == 0) { args.push_back(cur); cur.clear(); continue; }
            if (c != ' ') cur += c;
        }
        if (!cur.empty()) args.push_back(cur);
    }

    bool isShapeInterface(const CajetaClassPtr& c) { return CajetaClass::isShapeInterface(c); }

    CajetaClassPtr classNamed(const QualifiedNamePtr& q) {
        auto& cmap = CajetaType::getCanonicalMap();
        auto it = cmap.find(q->toCanonical());
        if (it == cmap.end()) it = cmap.find(q->getTypeName());
        return it == cmap.end() ? nullptr : std::dynamic_pointer_cast<CajetaClass>(it->second);
    }

    // The piece slot of argument `at` of `pattern`'s static method `method` taking `argc` arguments,
    // or false when that formal is not a parameter of the pattern bounded by a shape.
    bool pieceSlotOf(const CajetaClassPtr& pattern, const std::string& method, std::size_t argc, std::size_t at,
                     PieceSlot& slot) {
        const auto& tps = pattern->getTypeParameters();
        bool anyShape = false;
        for (auto& tp : tps)
            if (!tp.bounds.empty() && isShapeInterface(classNamed(tp.bounds.front()))) anyShape = true;
        if (!anyShape || pattern->getTemplateSource().empty()) return false;
        auto* unit = synth::parseSynthesizedUnit(pattern->getTemplateSource());
        CajetaParser::ClassDeclarationContext* decl = nullptr;
        for (auto* td : typeDeclarationsOf(unit))
            if ((decl = td->classDeclaration())) break;
        if (!decl || !decl->classBody() || !decl->typeParameters()) return false;
        for (auto* cbd : decl->classBody()->classBodyDeclaration()) {
            auto* member = cbd->memberDeclaration();
            auto* md = member ? member->methodDeclaration() : nullptr;
            if (!md || md->identifier()->getText() != method) continue;
            bool isStatic = false;
            for (auto* mod : cbd->modifier()) if (mod->getText() == "static") isStatic = true;
            auto* list = md->formalParameters() ? md->formalParameters()->formalParameterList() : nullptr;
            if (!isStatic || !list || list->formalParameter().size() != argc) continue;
            std::string formalType = list->formalParameter(at)->typeType()->getText();
            for (std::size_t k = 0; k < tps.size(); ++k) {
                if (tps[k].name != formalType || tps[k].bounds.empty()) continue;
                CajetaClassPtr shape = classNamed(tps[k].bounds.front());
                if (!isShapeInterface(shape)) continue;
                auto* tpc = decl->typeParameters()->typeParameter(k);
                if (!tpc || !tpc->typeBound() || tpc->typeBound()->typeType().empty()) continue;
                std::string boundName;
                slot.shapeArgs.clear();
                splitTypeText(tpc->typeBound()->typeType(0)->getText(), boundName, slot.shapeArgs);
                slot.classParam = k;
                slot.shapeClass = shape;
                return true;
            }
        }
        return false;
    }

    Shape readShape(const CajetaClassPtr& shapeClass) {
        Shape shape;
        shape.name = shapeClass->getQName()->getTypeName();
        if (shapeClass->getTemplateSource().empty())
            throw Exception("@Shape interface " + shape.name + " takes at least one type parameter (the element its "
                            "functions are over)", "CAJETA_ERROR_PIECE_SHAPE");
        for (auto& tp : shapeClass->getTypeParameters()) shape.typeParams.push_back(tp.name);
        auto* unit = synth::parseSynthesizedUnit(shapeClass->getTemplateSource());
        CajetaParser::InterfaceDeclarationContext* decl = nullptr;
        for (auto* td : typeDeclarationsOf(unit))
            if ((decl = td->interfaceDeclaration())) break;
        if (!decl || !decl->interfaceBody()) return shape;
        for (auto* ibd : decl->interfaceBody()->interfaceBodyDeclaration()) {
            auto* member = ibd->interfaceMemberDeclaration();
            auto* imd = member ? member->interfaceMethodDeclaration() : nullptr;
            auto* common = imd ? imd->interfaceCommonBodyDeclaration() : nullptr;
            if (!common) continue;
            ShapeFunction f;
            f.name = common->identifier()->getText();
            f.returnType = common->typeTypeOrVoid()->getText();
            if (auto* list = common->formalParameters()->formalParameterList()) {
                for (auto* fp : list->formalParameter()) {
                    f.paramTypes.push_back(fp->typeType()->getText());
                    f.paramNames.push_back(fp->variableDeclaratorId()->getText());
                }
            }
            if (common->methodBody() && common->methodBody()->block()) f.body = spanText(common->methodBody()->block());
            shape.functions.push_back(std::move(f));
        }
        return shape;
    }

    bool readsThis(const AbstractSyntaxNodePtr& node) {
        if (!node) return false;
        if (auto e = std::dynamic_pointer_cast<Expression>(node))
            if (e->kind() == ExprKind::This) return true;
        bool found = false;
        node->forEachSubNode([&](const AbstractSyntaxNodePtr& c) { if (!found && readsThis(c)) found = true; });
        return found;
    }

    // A function of the made class, from the literal or the lambda, typed by its shape function.
    struct MadeFunction {
        const ShapeFunction* shape = nullptr;
        std::vector<std::string> paramNames;
        std::vector<std::string> paramTypes;
        std::string source;
        ExpressionPtr expression;
        std::vector<std::string> reads;
    };

    std::string typeWord(const CajetaTypePtr& t) {
        return (t && t->getQName()) ? t->getQName()->getTypeName() : std::string("?");
    }

} // namespace

    bool MethodCallExpression::hasPieceArgument() const {
        for (auto& p : parameters) {
            if (std::dynamic_pointer_cast<PieceLiteralExpression>(p.expression)) return true;
            if (std::dynamic_pointer_cast<LambdaExpression>(p.expression)) return true;
        }
        return false;
    }

    void MethodCallExpression::expandPieceArguments(CajetaModulePtr module) {
        if (pieceExpanded) return;
        pieceExpanded = true;
        int found = -1;
        bool held = false;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            auto& e = parameters[i].expression;
            if (std::dynamic_pointer_cast<PieceLiteralExpression>(e) || std::dynamic_pointer_cast<LambdaExpression>(e)) {
                if (found < 0) found = (int) i;
            }
        }
        auto recvId = getChildren().empty() ? nullptr
            : std::dynamic_pointer_cast<IdentifierExpression>(getChildren().front());
        // A function-typed local passed where a lambda could be written: looked up only for a call on a named receiver.
        std::vector<bool> closure(parameters.size(), false);
        if (found < 0 && recvId && !module->getScopeStack().isEmpty()) {
            ScopePtr here = module->getScopeStack().peek();
            for (std::size_t i = 0; i < parameters.size(); ++i) {
                auto id = std::dynamic_pointer_cast<IdentifierExpression>(parameters[i].expression);
                if (!id) continue;
                FieldPtr field;
                try { field = here->getField(id->getTextValue()); } catch (...) { field = nullptr; }
                if (field && std::dynamic_pointer_cast<CajetaFunctionType>(field->getType())) {
                    closure[i] = true;
                    held = true;
                }
            }
        }
        if (found < 0 && !held) return;
        bool isLiteral = found >= 0 && std::dynamic_pointer_cast<PieceLiteralExpression>(parameters[found].expression);
        auto refuseLiteral = [&]() {
            if (isLiteral)
                throw Exception("a piece literal is written as the argument of a pattern's static method (`Reduce.of(piece "
                                "{ ... })`); '" + methodCallName + "' here is not one", "CAJETA_ERROR_PIECE_LITERAL");
        };
        if (!recvId) { refuseLiteral(); return; }
        CajetaClassPtr pattern;
        try {
            pattern = std::dynamic_pointer_cast<CajetaClass>(
                CajetaType::resolveNamed(QualifiedName::getOrCreate(recvId->getTextValue()), module));
        } catch (...) { pattern = nullptr; }
        if (!pattern || !pattern->isTemplate() || pattern->isInterface()) { refuseLiteral(); return; }

        // `name:` gives the made class its name and is not an argument of the method.
        std::string givenName;
        std::vector<MethodCallParameter> values;
        std::vector<bool> valueIsClosure;
        int at = -1;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            const std::string& label = parameters[i].label;
            auto text = std::dynamic_pointer_cast<TextLiteralExpression>(parameters[i].expression);
            if ((label == "name:" || label == "name") && text) {
                givenName = text->getRawValue();
                if (givenName.size() >= 2 && givenName.front() == '"') givenName = givenName.substr(1, givenName.size() - 2);
                continue;
            }
            if ((int) i == found) at = (int) values.size();
            values.push_back(parameters[i]);
            valueIsClosure.push_back(closure[i]);
        }
        PieceSlot slot;
        if (found < 0) {
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (!valueIsClosure[i]) continue;
                if (pieceSlotOf(pattern, methodCallName, values.size(), i, slot))
                    throw Exception(simpleName(pattern) + "." + methodCallName + " takes a lambda or a piece literal written "
                                    "at the call: a variable or parameter holds a closure, and the pattern cannot read "
                                    "its body", "CAJETA_ERROR_PIECE_LITERAL");
            }
            return;
        }
        if (!pieceSlotOf(pattern, methodCallName, values.size(), (std::size_t) at, slot)) { refuseLiteral(); return; }

        Shape shape = readShape(slot.shapeClass);
        const std::string patternName = simpleName(pattern);
        auto shapeFunction = [&](const std::string& name) -> const ShapeFunction* {
            for (auto& f : shape.functions) if (f.name == name) return &f;
            return nullptr;
        };

        std::vector<MadeFunction> made;
        int ordinal = 0;
        if (auto literal = std::dynamic_pointer_cast<PieceLiteralExpression>(values[at].expression)) {
            ordinal = literal->pieceOrdinal;
            for (auto& f : literal->getFunctions()) {
                const ShapeFunction* sf = shapeFunction(f.name);
                if (!sf)
                    throw Exception("piece literal for " + patternName + ": " + shape.name + " names no function '" + f.name
                                    + "'", "CAJETA_ERROR_PIECE_SHAPE");
                if (f.paramNames.size() != sf->paramNames.size())
                    throw Exception("piece literal for " + patternName + ": '" + f.name + "' takes "
                                    + std::to_string(sf->paramNames.size()) + " parameter(s) in " + shape.name + ", "
                                    + std::to_string(f.paramNames.size()) + " given", "CAJETA_ERROR_PIECE_SHAPE");
                for (auto& m : made)
                    if (m.shape == sf)
                        throw Exception("piece literal for " + patternName + ": '" + f.name + "' is given twice",
                                        "CAJETA_ERROR_PIECE_SHAPE");
                MadeFunction m;
                m.shape = sf;
                m.paramNames = f.paramNames;
                for (std::size_t i = 0; i < f.paramTypes.size(); ++i)
                    m.paramTypes.push_back(f.paramTypes[i].empty() ? sf->paramTypes[i] : f.paramTypes[i]);
                m.source = f.source;
                m.expression = f.expression;
                made.push_back(std::move(m));
            }
        } else {
            auto lambda = std::dynamic_pointer_cast<LambdaExpression>(values[at].expression);
            ordinal = lambda->pieceOrdinal;
            const ShapeFunction* only = nullptr;
            std::string open;
            int count = 0;
            for (auto& f : shape.functions) {
                if (!f.body.empty()) continue;
                only = &f;
                ++count;
                open += (open.empty() ? "" : ", ") + f.name;
            }
            if (count != 1)
                throw Exception(patternName + "." + methodCallName + " takes a piece literal, not a lambda: " + shape.name
                                + " leaves " + std::to_string(count) + " functions to the piece (" + open + ")",
                                "CAJETA_ERROR_PIECE_SHAPE");
            if (lambda->getBodySource().empty())
                throw Exception("a lambda piece is one expression (`(v) -> v * v`); a block body is not taken",
                                "CAJETA_ERROR_PIECE_LITERAL");
            if (lambda->getParamNames().size() > only->paramNames.size())
                throw Exception("lambda piece for " + patternName + ": " + shape.name + "." + only->name + " takes "
                                + std::to_string(only->paramNames.size()) + " parameter(s), "
                                + std::to_string(lambda->getParamNames().size()) + " given", "CAJETA_ERROR_PIECE_SHAPE");
            MadeFunction m;
            m.shape = only;
            m.paramTypes = only->paramTypes;
            for (std::size_t i = 0; i < only->paramNames.size(); ++i)
                m.paramNames.push_back(i < lambda->getParamNames().size() ? lambda->getParamNames()[i]
                                                                           : "pieceUnused" + std::to_string(i));
            m.source = lambda->getBodySource();
            m.expression = std::dynamic_pointer_cast<Expression>(lambda->getBody());
            made.push_back(std::move(m));
        }

        // Captured scalars, in first-use order; anything else read from the surroundings is refused.
        std::vector<std::string> captures;
        std::vector<CajetaTypePtr> captureTypes;
        CajetaClassPtr enclosing = module->getStructureStack().empty() ? nullptr : module->getStructureStack().back();
        ScopePtr scope = module->getScopeStack().isEmpty() ? nullptr : module->getScopeStack().peek();
        for (auto& m : made) {
            if (readsThis(m.expression))
                throw Exception("a lambda or literal piece reads `this`; only scalar locals of the enclosing method are "
                                "captured", "CAJETA_ERROR_PIECE_CAPTURE");
            std::set<std::string> bound(m.paramNames.begin(), m.paramNames.end());
            std::vector<std::string> names;
            LambdaExpression::freeIdentifiers(m.expression, bound, names);
            for (auto& name : names) {
                FieldPtr field;
                try { field = scope ? scope->getField(name) : nullptr; } catch (...) { field = nullptr; }
                if (!field) {
                    if (enclosing && enclosing->getProperties().find(name) != enclosing->getProperties().end())
                        throw Exception("a lambda or literal piece reads the field '" + name + "'; copy it to a scalar "
                                        "local and read that", "CAJETA_ERROR_PIECE_CAPTURE");
                    continue;
                }
                CajetaTypePtr type = field->getType();
                int flags = type ? type->getTypeFlags() : 0;
                bool scalar = (flags & PRIMITIVE_FLAG) && (flags & (INT_FLAG | FLOAT_FLAG))
                    && !(flags & (VECTOR_FLAG | MATRIX_FLAG)) && !std::dynamic_pointer_cast<CajetaArray>(type);
                if (!scalar)
                    throw Exception("a lambda or literal piece reads '" + name + "', a "
                                    + (type ? type->toCanonical() : std::string("?"))
                                    + "; only scalar locals of the enclosing method are captured",
                                    "CAJETA_ERROR_PIECE_CAPTURE");
                m.reads.push_back(name);
                bool known = false;
                for (auto& c : captures) if (c == name) known = true;
                if (!known) { captures.push_back(name); captureTypes.push_back(type); }
            }
        }

        // The pattern's arguments: the explicit ones over its other parameters, then defaults.
        const auto& tps = pattern->getTypeParameters();
        std::vector<CajetaTypePtr> given;
        std::vector<std::string> names;
        std::size_t next = 0;
        for (std::size_t i = 0; i < explicitMethodTypeArgs.size(); ++i) {
            std::string name = i < explicitMethodTypeArgNames.size() ? explicitMethodTypeArgNames[i] : std::string();
            if (name.empty()) {
                while (next < tps.size() && next == slot.classParam) ++next;
                if (next >= tps.size())
                    throw Exception(patternName + "." + methodCallName + ": more template arguments than " + patternName
                                    + " has parameters beside its piece", "CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT");
                name = tps[next++].name;
            }
            if (name == tps[slot.classParam].name)
                throw Exception(patternName + "." + methodCallName + ": '" + name + "' is the lambda or literal given as "
                                "the argument", "CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT");
            given.push_back(explicitMethodTypeArgs[i]);
            names.push_back(name);
        }
        CajetaTypePtr standIn = CajetaType::getCanonicalMap().find("int32")->second;
        given.push_back(standIn);
        names.push_back(tps[slot.classParam].name);
        std::vector<CajetaTypePtr> full = CajetaClass::placeNamedArgsFor(patternName, tps, given, names,
                                                                          /*fillTrailing=*/true, pattern.get());

        // The made class: a template over the shape's parameters and one per captured scalar.
        MethodPtr method = module->getCurrentMethod();
        std::string className = !givenName.empty() ? givenName
            : (enclosing ? simpleName(enclosing) : std::string("Unit")) + "_"
                  + (method ? method->getName() : std::string("init")) + "_piece" + std::to_string(ordinal);
        std::string params;
        for (auto& tp : shape.typeParams) params += (params.empty() ? "" : ", ") + tp;
        for (std::size_t i = 0; i < captures.size(); ++i) params += ", PieceKept" + std::to_string(i);
        std::string text = "public final class " + className + "<" + params + "> {\n";
        std::string ctorFormals, ctorBody;
        for (std::size_t i = 0; i < captures.size(); ++i) {
            text += "    public PieceKept" + std::to_string(i) + " " + captures[i] + ";\n";
            ctorFormals += (i ? ", " : "") + std::string("PieceKept") + std::to_string(i) + " kept" + std::to_string(i);
            ctorBody += " this." + captures[i] + " #= kept" + std::to_string(i) + ";";
        }
        text += "    public " + className + "(" + ctorFormals + ") {" + ctorBody + " return; }\n";
        std::set<std::string> givenNames;
        for (auto& m : made) {
            givenNames.insert(m.shape->name);
            std::string formals;
            for (std::size_t i = 0; i < m.paramNames.size(); ++i)
                formals += (i ? ", " : "") + m.paramTypes[i] + " " + m.paramNames[i];
            text += "    @Device\n    public " + std::string(m.reads.empty() ? "static " : "") + m.shape->returnType + " "
                 + m.shape->name + "(" + formals + ") { return (" + m.shape->returnType + ") (" + m.source + "); }\n";
        }
        for (auto& f : shape.functions) {
            if (f.body.empty() || givenNames.count(f.name)) continue;
            std::string formals;
            for (std::size_t i = 0; i < f.paramNames.size(); ++i)
                formals += (i ? ", " : "") + f.paramTypes[i] + " " + f.paramNames[i];
            text += "    @Device\n    public static " + f.returnType + " " + f.name + "(" + formals + ") " + f.body + "\n";
        }
        text += "}";

        const std::string package = module->getQName()->getPackageName();
        const std::string canonical = package.empty() ? className : package + "." + className;
        auto& cmap = CajetaType::getCanonicalMap();
        CajetaClassPtr madeTemplate;
        if (auto it = cmap.find(canonical); it != cmap.end()) {
            madeTemplate = std::dynamic_pointer_cast<CajetaClass>(it->second);
            if (!madeTemplate || madeTemplate->getTemplateSource() != text)
                throw Exception("the piece at " + patternName + "." + methodCallName + " would be class '" + canonical
                                + "', which is already declared" + (givenName.empty() ? "" : "; two literals given one "
                                "name are refused"), "CAJETA_ERROR_PIECE_LITERAL");
        } else {
            auto* unit = synth::parseSynthesizedUnit((package.empty() ? std::string() : "package " + package + ";\n") + text);
            CajetaParser::ClassDeclarationContext* decl = nullptr;
            for (auto* td : typeDeclarationsOf(unit))
                if ((decl = td->classDeclaration())) break;
            if (!decl)
                throw Exception("the piece at " + patternName + "." + methodCallName + " did not read as a class:\n" + text,
                                "CAJETA_ERROR_PIECE_LITERAL");
            xref::SyntheticSourceScope xrefMask;
            auto& stack = module->getStructureStack();
            std::list<CajetaClassPtr> saved;
            saved.swap(stack);
            try {
                CajetaLlvmVisitor visitor(module);
                visitor.visitClassDeclaration(decl);
            } catch (...) {
                stack.clear();
                stack.swap(saved);
                throw;
            }
            stack.clear();
            stack.swap(saved);
            auto registered = cmap.find(canonical);
            madeTemplate = registered == cmap.end() ? nullptr : std::dynamic_pointer_cast<CajetaClass>(registered->second);
            if (!madeTemplate)
                throw Exception("the piece at " + patternName + "." + methodCallName + " was not registered as '"
                                + canonical + "'", "CAJETA_ERROR_PIECE_LITERAL");
            madeTemplate->setTemplateSource(text);
        }

        std::vector<CajetaTypePtr> madeArgs;
        for (std::size_t i = 0; i < shape.typeParams.size(); ++i) {
            std::string arg = i < slot.shapeArgs.size() ? slot.shapeArgs[i] : std::string();
            CajetaTypePtr bound;
            for (std::size_t k = 0; k < tps.size(); ++k)
                if (tps[k].name == arg) bound = full[k];
            if (!bound) {
                try { bound = CajetaType::resolveNamed(QualifiedName::getOrCreate(arg), module); } catch (...) { }
            }
            if (!bound)
                throw Exception(patternName + ": the shape argument '" + arg + "' of " + shape.name + " is neither one of "
                                + patternName + "'s parameters nor a type", "CAJETA_ERROR_PIECE_SHAPE");
            madeArgs.push_back(bound);
        }
        for (auto& t : captureTypes) madeArgs.push_back(t);
        CajetaClassPtr madeClass = madeTemplate->instantiate(madeArgs);
        full[slot.classParam] = madeClass;

        std::string creator = "heap " + className + "<";
        for (std::size_t i = 0; i < madeArgs.size(); ++i) creator += (i ? ", " : "") + typeWord(madeArgs[i]);
        creator += ">(";
        for (std::size_t i = 0; i < captures.size(); ++i) creator += (i ? ", " : "") + captures[i];
        creator += ")";
        values[at].expression = Expression::fromContext(synth::parseExpressionFragment(creator));
        values[at].callerTransferred = true;
        values[at].label.clear();
        parameters = std::move(values);
        pieceReceiver = pattern->instantiate(full);
        explicitMethodTypeArgs.clear();
        explicitMethodTypeArgNames.clear();
    }

} // namespace cajeta
