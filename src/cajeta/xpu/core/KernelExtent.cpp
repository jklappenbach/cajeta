#include "KernelExtent.h"

#include "XpuAttributes.h"

#include "KernelManifest.h"
#include "cajeta/error/Exception.h"
#include "cajeta/xpu/lowering/KernelLowering.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/type/CajetaConstantType.h"
#include "cajeta/asn/Block.h"
#include "cajeta/asn/Statement.h"
#include "cajeta/asn/expression/BinaryOpExpression.h"
#include "cajeta/asn/expression/Identifier.h"
#include "cajeta/asn/expression/LiteralExpression.h"

#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <algorithm>
#include <functional>
#include <cctype>
#include <map>

namespace cajeta::xpu {

namespace {

    const char* const kRefused = "CAJETA_ERROR_XPU_EXTENT";

    // A sum of products while it is worked out: names (sorted) to the whole number they are taken.
    using Sum = std::map<std::vector<std::string>, int64_t>;

    [[noreturn]] void refuse(const std::string& why) { throw Exception(why, kRefused); }

    int64_t times(int64_t a, int64_t b) {
        int64_t out = 0;
        if (__builtin_mul_overflow(a, b, &out)) refuse("a number in it does not fit 64 bits");
        return out;
    }

    int64_t plus(int64_t a, int64_t b) {
        int64_t out = 0;
        if (__builtin_add_overflow(a, b, &out)) refuse("a number in it does not fit 64 bits");
        return out;
    }

    Sum added(Sum a, const Sum& b, int64_t sign) {
        for (auto& [names, n] : b) {
            int64_t& into = a[names];
            into = plus(into, times(n, sign));
        }
        return a;
    }

    Sum multiplied(const Sum& a, const Sum& b) {
        Sum out;
        for (auto& [left, m] : a)
            for (auto& [right, n] : b) {
                std::vector<std::string> names = left;
                names.insert(names.end(), right.begin(), right.end());
                std::sort(names.begin(), names.end());
                int64_t& into = out[names];
                into = plus(into, times(m, n));
            }
        return out;
    }

    // What a call `Owner.method(a, b)` in an extent stands for (spec 2.9), given its arguments as sums.
    using Called = std::function<Sum(const std::string& owner, const std::string& method, const std::vector<Sum>& args)>;

    class Reader {
    public:
        explicit Reader(const std::string& text, Called called = {}) : text(text), called(std::move(called)) {}

        Sum all() {
            Sum out = sum();
            skip();
            if (at < text.size()) refuse(std::string("'") + text[at] + "' is not one of + - * ( )");
            return out;
        }

    private:
        void skip() { while (at < text.size() && std::isspace((unsigned char) text[at])) ++at; }

        bool take(char c) {
            skip();
            if (at >= text.size() || text[at] != c) return false;
            ++at;
            return true;
        }

        Sum sum() {
            Sum out = product();
            for (;;) {
                if (take('+')) out = added(std::move(out), product(), 1);
                else if (take('-')) out = added(std::move(out), product(), -1);
                else return out;
            }
        }

        Sum product() {
            Sum out = one();
            while (take('*')) out = multiplied(out, one());
            return out;
        }

        Sum one() {
            skip();
            if (take('-')) return multiplied(Sum{{{}, -1}}, one());
            if (take('(')) {
                Sum out = sum();
                if (!take(')')) refuse("a ( is not closed");
                return out;
            }
            if (at >= text.size()) refuse("it ends where a name or a number should be");
            const unsigned char c = (unsigned char) text[at];
            if (std::isdigit(c)) {
                int64_t n = 0;
                for (; at < text.size() && std::isdigit((unsigned char) text[at]); ++at)
                    n = plus(times(n, 10), text[at] - '0');
                while (at < text.size() && (text[at] == 'L' || text[at] == 'l' || text[at] == 'u' || text[at] == 'U')) ++at;
                if (at < text.size() && (text[at] == '.' || std::isalpha((unsigned char) text[at])))
                    refuse("a number in it is not a whole number");
                return Sum{{{}, n}};
            }
            if (std::isalpha(c) || c == '_') {
                size_t from = at;
                while (at < text.size() && (std::isalnum((unsigned char) text[at]) || text[at] == '_')) ++at;
                std::string name = text.substr(from, at - from);
                skip();
                if (at < text.size() && text[at] == '.' && called) {
                    ++at;
                    skip();
                    size_t start = at;
                    while (at < text.size() && (std::isalnum((unsigned char) text[at]) || text[at] == '_')) ++at;
                    const std::string method = text.substr(start, at - start);
                    if (method.empty() || !take('(')) refuse("'" + name + ".' is not followed by a call");
                    std::vector<Sum> args;
                    if (!take(')')) {
                        do { args.push_back(sum()); } while (take(','));
                        if (!take(')')) refuse("the call of '" + name + "." + method + "' is not closed");
                    }
                    return called(name, method, args);
                }
                if (at < text.size() && (text[at] == '.' || text[at] == '('))
                    refuse("'" + name + "' is used as more than a name; an extent is names, whole numbers, + - * and ( )");
                return Sum{{{name}, 1}};
            }
            refuse(std::string("'") + text[at] + "' is not one of + - * ( )");
        }

        const std::string& text;
        Called called;
        size_t at = 0;
    };

    KernelExtent ordered(const std::string& text, const Sum& sum) {
        KernelExtent out;
        out.text = text;
        for (auto& [names, n] : sum)
            if (n != 0) out.terms.push_back({n, names});
        // Higher products first, then by name; the number alone last.
        std::stable_sort(out.terms.begin(), out.terms.end(), [](const ExtentTerm& a, const ExtentTerm& b) {
            if (a.names.size() != b.names.size()) return a.names.size() > b.names.size();
            return a.names < b.names;
        });
        return out;
    }

    Sum sumOf(const KernelExtent& e) {
        Sum out;
        for (const ExtentTerm& t : e.terms) out[t.names] = t.factor;
        return out;
    }

    bool isExtent(const AnnotationInstancePtr& a) {
        return a && a->getName() && a->getName()->getTypeName() == XpuAttr::Extent;
    }

    std::string writtenIn(const AnnotationInstance& a) {
        const AnnotationArg* arg = a.findArg("value");
        if (!arg) return {};
        if (!arg->sourceText.empty()) return arg->sourceText;
        if (arg->kind == AnnotationArgKind::Int64) return std::to_string(arg->i64Val);
        return arg->strVal;
    }

    bool isBuffer(const CajetaTypePtr& type) {
        auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
        return klass && klass->toCanonical().rfind("cajeta.xpu.KernelBuffer", 0) == 0;
    }

    bool isWholeNumber(const CajetaTypePtr& type) {
        llvm::Type* t = type ? type->getLlvmType() : nullptr;
        return t && t->isIntegerTy() && t->getIntegerBitWidth() >= 8 && !std::dynamic_pointer_cast<CajetaClass>(type);
    }

    // The return of a view's `extent`, as a sum over its parameters' names.
    Sum sumOfReturn(const ExpressionPtr& e) {
        if (auto number = std::dynamic_pointer_cast<IntegerLiteralExpression>(e)) {
            int64_t n = 0;
            for (char c : number->getRawValue()) {
                if (!std::isdigit((unsigned char) c)) break;
                n = plus(times(n, 10), c - '0');
            }
            return n ? Sum{{{}, n}} : Sum{};
        }
        if (auto name = std::dynamic_pointer_cast<IdentifierExpression>(e)) return Sum{{{name->getTextValue()}, 1}};
        if (auto op = std::dynamic_pointer_cast<BinaryOpExpression>(e); op && op->getChildren().size() == 2) {
            Sum l = sumOfReturn(std::dynamic_pointer_cast<Expression>(op->getChildren()[0]));
            Sum r = sumOfReturn(std::dynamic_pointer_cast<Expression>(op->getChildren()[1]));
            if (op->getBinaryOp() == BINARY_OP_ADD) return added(std::move(l), r, 1);
            if (op->getBinaryOp() == BINARY_OP_SUB) return added(std::move(l), r, -1);
            if (op->getBinaryOp() == BINARY_OP_MUL) return multiplied(l, r);
        }
        refuse("it returns something other than names, whole numbers, + - * and ( )");
    }

    // What `Owner.name(args)` stands for in an extent of `kernel` (spec 2.9, 2.10): the one `return` of that
    // static `@Device` method, with the arguments put in for its parameters.
    Sum calledExtent(const MethodPtr& kernel, const std::string& owner, const std::string& name, const std::vector<Sum>& args) {
        const std::string what = "'" + owner + "." + name + "'";
        CajetaClassPtr klass;
        if (auto parent = kernel->getParent()) {
            auto& names = parent->getTypeParameters();
            auto& types = parent->getTypeArguments();
            for (size_t i = 0; i < names.size() && i < types.size(); ++i)
                if (names[i].name == owner) klass = std::dynamic_pointer_cast<CajetaClass>(types[i]);
        }
        if (!klass)
            for (auto& entry : CajetaType::getCanonicalMap()) {
                auto c = std::dynamic_pointer_cast<CajetaClass>(entry.second);
                if (!c) continue;
                const std::string canon = c->toCanonical();
                if (canon == owner || canon.substr(canon.find_last_of('.') + 1) == owner) { klass = c; break; }
            }
        if (!klass) refuse("'" + owner + "' in " + what + " is not a class or a type parameter of the kernel's class");
        MethodPtr found;
        for (auto& entry : klass->getMethods())
            if (entry.second && entry.second->getName() == name && entry.second->getParameterList().size() == args.size())
                found = entry.second;
        if (!found) refuse(what + " is not a method of " + klass->toCanonical() + " taking " + std::to_string(args.size()));
        if (!found->isStatic() || !found->findAnnotation("Device")) refuse(what + " is not a static @Device method");
        if (!found->getReturnType() || !isWholeNumber(found->getReturnType())) refuse(what + " does not return a whole number");
        std::map<std::string, Sum> put;
        size_t at = 0;
        for (auto& p : found->getParameterList()) {
            if (!p || !isWholeNumber(p->getType())) refuse(what + " takes something other than whole numbers");
            put[p->getName()] = args[at++];
        }
        BlockPtr block = found->getBlock();
        std::shared_ptr<ReturnStatement> only;
        if (block && block->getChildren().size() == 1) {
            auto node = block->getChildren()[0];
            only = std::dynamic_pointer_cast<ReturnStatement>(node);
            if (!only && node && node->getChildren().size() == 1)
                only = std::dynamic_pointer_cast<ReturnStatement>(node->getChildren()[0]);
        }
        if (!only || !only->getExpression()) refuse(what + " is not one return of an expression");
        Sum body;
        try {
            body = sumOfReturn(only->getExpression());
        } catch (Exception& e) {
            refuse(what + ": " + e.getMessage());
        }
        Sum out;
        for (auto& [names, n] : body) {
            Sum product{{{}, n}};
            for (const std::string& each : names) {
                auto with = put.find(each);
                if (with == put.end()) refuse(what + " returns '" + each + "', which is not one of its parameters");
                product = multiplied(product, with->second);
            }
            out = added(std::move(out), product, 1);
        }
        return out;
    }

    // The extent `parameter` of `method` states, checked against the rest of the method; none when it states none.
    std::optional<KernelExtent> extentOf(const MethodPtr& method, const FormalParameterPtr& parameter) {
        unsigned stated = 0;
        AnnotationInstancePtr first;
        for (auto& a : parameter->getAnnotationInstances())
            if (isExtent(a)) { if (!first) first = a; ++stated; }
        if (!stated) return std::nullopt;
        const std::string where = "@Extent on parameter '" + parameter->getName() + "' of '" + method->getName() + "': ";
        SourceSite at = method->declarationSite();
        auto refused = [&](const std::string& why) -> Exception {
            return Exception(where + why + " (kernel-buffer-extents spec 2)", kRefused, at.file, at.line, at.column);
        };
        if (!isKernel(*method)) throw refused("only a kernel's buffer parameter states an extent");
        if (!isBuffer(parameter->getType())) throw refused("the parameter is not a KernelBuffer");
        if (stated > 1) throw refused("it is stated twice");
        const std::string text = writtenIn(*first);
        if (text.empty()) throw refused("it says nothing; write @Extent(n * m)");
        Sum sum;
        try {
            sum = Reader(text, [&](const std::string& owner, const std::string& name, const std::vector<Sum>& args) {
                return calledExtent(method, owner, name, args);
            }).all();
        } catch (Exception& e) {
            throw refused("in '" + text + "', " + e.getMessage());
        }
        // A class template's value stands for its name.
        std::map<std::string, int64_t> values;
        if (auto owner = method->getParent()) {
            auto& names = owner->getTypeParameters();
            auto& args = owner->getTypeArguments();
            for (size_t i = 0; i < names.size() && i < args.size(); ++i)
                if (auto c = std::dynamic_pointer_cast<CajetaConstantType>(args[i])) values[names[i].name] = c->getValue();
        }
        Sum settled;
        for (auto& [names, n] : sum) {
            std::vector<std::string> kept;
            int64_t factor = n;
            for (const std::string& name : names) {
                if (auto v = values.find(name); v != values.end()) {
                    try { factor = times(factor, v->second); }
                    catch (Exception& e) { throw refused("in '" + text + "', " + e.getMessage()); }
                    continue;
                }
                FormalParameterPtr named;
                for (auto& p : method->getParameterList())
                    if (p && p->getName() == name) named = p;
                if (!named || !isWholeNumber(named->getType()))
                    throw refused("in '" + text + "', '" + name + "' is not an integer parameter of the kernel or of its "
                                  "class template");
                kept.push_back(name);
            }
            int64_t& into = settled[kept];
            try { into = plus(into, factor); }
            catch (Exception& e) { throw refused("in '" + text + "', " + e.getMessage()); }
        }
        return ordered(text, settled);
    }

    const char* const kGridRefused = "CAJETA_ERROR_XPU_GRID";

    // Reads one dimension of a grid: names, whole numbers, `+ - * /` and parentheses.
    class GridReader {
    public:
        explicit GridReader(const std::string& text) : text(text) {}

        std::shared_ptr<GridExpr> all() {
            auto out = sum();
            skip();
            if (at < text.size()) refuse(std::string("'") + text[at] + "' is not one of + - * / ( )");
            return out;
        }

    private:
        [[noreturn]] void refuse(const std::string& why) { throw Exception(why, kGridRefused); }

        void skip() { while (at < text.size() && std::isspace((unsigned char) text[at])) ++at; }

        bool take(char c) {
            skip();
            if (at >= text.size() || text[at] != c) return false;
            ++at;
            return true;
        }

        static std::shared_ptr<GridExpr> of(GridExpr::Kind kind, std::shared_ptr<GridExpr> l, std::shared_ptr<GridExpr> r) {
            auto out = std::make_shared<GridExpr>();
            out->kind = kind;
            out->left = std::move(l);
            out->right = std::move(r);
            return out;
        }

        std::shared_ptr<GridExpr> sum() {
            auto out = product();
            for (;;) {
                if (take('+')) out = of(GridExpr::Add, out, product());
                else if (take('-')) out = of(GridExpr::Sub, out, product());
                else return out;
            }
        }

        std::shared_ptr<GridExpr> product() {
            auto out = one();
            for (;;) {
                if (take('*')) out = of(GridExpr::Mul, out, one());
                else if (take('/')) out = of(GridExpr::Div, out, one());
                else return out;
            }
        }

        std::shared_ptr<GridExpr> one() {
            skip();
            if (take('(')) {
                auto out = sum();
                if (!take(')')) refuse("a ( is not closed");
                return out;
            }
            if (at >= text.size()) refuse("it ends where a name or a number should be");
            const unsigned char c = (unsigned char) text[at];
            auto out = std::make_shared<GridExpr>();
            if (std::isdigit(c)) {
                int64_t n = 0;
                for (; at < text.size() && std::isdigit((unsigned char) text[at]); ++at)
                    n = plus(times(n, 10), text[at] - '0');
                while (at < text.size() && (text[at] == 'L' || text[at] == 'l' || text[at] == 'u' || text[at] == 'U')) ++at;
                if (at < text.size() && (text[at] == '.' || std::isalpha((unsigned char) text[at])))
                    refuse("a number in it is not a whole number");
                out->number = n;
                return out;
            }
            if (std::isalpha(c) || c == '_') {
                size_t from = at;
                while (at < text.size() && (std::isalnum((unsigned char) text[at]) || text[at] == '_')) ++at;
                out->kind = GridExpr::Name;
                out->name = text.substr(from, at - from);
                skip();
                if (at < text.size() && (text[at] == '.' || text[at] == '('))
                    refuse("'" + out->name + "' is used as more than a name; a grid is names, whole numbers, + - * / and ( )");
                return out;
            }
            refuse(std::string("'") + text[at] + "' is not one of + - * / ( )");
        }

        const std::string& text;
        size_t at = 0;
    };

    // Puts a class template's value in place of its name, and refuses a name that is neither that nor one of
    // the kernel's integer parameters.
    void settleGrid(GridExpr& e, const MethodPtr& method, const std::map<std::string, int64_t>& values) {
        if (e.kind == GridExpr::Number) return;
        if (e.kind != GridExpr::Name) {
            settleGrid(*e.left, method, values);
            settleGrid(*e.right, method, values);
            return;
        }
        if (auto v = values.find(e.name); v != values.end()) {
            e.kind = GridExpr::Number;
            e.number = v->second;
            return;
        }
        for (auto& p : method->getParameterList())
            if (p && p->getName() == e.name && isWholeNumber(p->getType())) return;
        throw Exception("'" + e.name + "' is not an integer parameter of the kernel or of its class template", kGridRefused);
    }

} // namespace

std::optional<KernelGrid> kernelGrid(const MethodPtr& method) {
    if (!method) return std::nullopt;
    AnnotationInstancePtr stated = method->findAnnotation(XpuAttr::Grid);
    if (!stated) return std::nullopt;
    const std::string where = "@Grid on '" + method->getName() + "': ";
    SourceSite at = method->declarationSite();
    auto refused = [&](const std::string& why) -> Exception {
        return Exception(where + why + " (kernel-buffer-extents spec 8)", kGridRefused, at.file, at.line, at.column);
    };
    if (!isKernel(*method)) throw refused("only a kernel states a grid");
    if (stated->getArgs().empty()) throw refused("it states nothing; write @Grid(x = n)");
    std::map<std::string, int64_t> values;
    if (auto owner = method->getParent()) {
        auto& names = owner->getTypeParameters();
        auto& args = owner->getTypeArguments();
        for (size_t i = 0; i < names.size() && i < args.size(); ++i)
            if (auto c = std::dynamic_pointer_cast<CajetaConstantType>(args[i])) values[names[i].name] = c->getValue();
    }
    KernelGrid out;
    for (const AnnotationArg& arg : stated->getArgs()) {
        const int d = arg.name == "x" ? 0 : arg.name == "y" ? 1 : arg.name == "z" ? 2 : -1;
        if (d < 0) throw refused("'" + arg.name + "' is not a dimension; a grid has x, y and z");
        if (out.dim[d]) throw refused("'" + arg.name + "' is stated twice");
        std::string text = arg.sourceText;
        if (text.empty()) text = arg.kind == AnnotationArgKind::Int64 ? std::to_string(arg.i64Val) : arg.strVal;
        if (text.empty()) throw refused("'" + arg.name + "' says nothing");
        try {
            out.dim[d] = GridReader(text).all();
            settleGrid(*out.dim[d], method, values);
        } catch (Exception& e) {
            throw refused("in '" + text + "', " + e.getMessage());
        }
        out.text[d] = text;
    }
    return out;
}

KernelExtent parseExtent(const std::string& text) {
    return ordered(text, Reader(text).all());
}

std::string toString(const KernelExtent& extent) {
    if (extent.terms.empty()) return "0";
    std::string out;
    for (const ExtentTerm& t : extent.terms) {
        const bool negative = t.factor < 0;
        // The lowest number has no positive twin; it is written as it is.
        const std::string size = t.factor == INT64_MIN ? "9223372036854775808" : std::to_string(negative ? -t.factor : t.factor);
        if (out.empty()) out = negative ? "-" : "";
        else out += negative ? " - " : " + ";
        if (t.names.empty()) { out += size; continue; }
        if (size != "1") out += size + "*";
        for (size_t i = 0; i < t.names.size(); ++i) out += (i ? "*" : "") + t.names[i];
    }
    return out;
}

std::vector<std::optional<KernelExtent>> kernelExtents(const MethodPtr& kernel) {
    std::vector<std::optional<KernelExtent>> out;
    for (auto& p : kernel->getParameterList()) out.push_back(p ? extentOf(kernel, p) : std::nullopt);
    return out;
}

std::vector<std::pair<std::string, unsigned>> unstatedBuffers(const MethodPtr& kernel, llvm::LLVMContext& ctx,
                                                              const std::map<unsigned, unsigned>& checks,
                                                              const std::string& target) {
    std::vector<std::pair<std::string, unsigned>> out;
    if (checks.empty()) return out;
    auto stated = kernelExtents(kernel);
    auto params = kernel->getParameterList();
    std::vector<KernelArgument> args = kernelArguments(kernel, ctx);
    for (auto& [place, n] : checks) {
        if (place >= args.size() || n == 0) continue;
        bool states = false;
        for (size_t p = 0; p < stated.size() && p < params.size(); ++p)
            states = states || (stated[p] && params[p]->getName() == args[place].name);
        if (states) continue;
        out.push_back({args[place].name, n});
        if (std::getenv("CAJETA_XPU_UNSTATED"))
            fprintf(stderr, "cajeta: note: [xpu-kernel-unstated] %s on %s: buffer '%s' states no @Extent and has %u bounds "
                    "check%s at each access\n", qualifiedKernelName(kernel).c_str(), target.c_str(),
                    args[place].name.c_str(), n, n == 1 ? "" : "s");
    }
    return out;
}

namespace {

    // A grid dimension as the proof reads it: `#7` a number, `a3` an argument, `(/ L R)` an operation.
    bool gridText(const GridExpr& e, const std::vector<KernelArgument>& args, size_t most, std::string& out) {
        if (e.kind == GridExpr::Number) { out += "#" + std::to_string(e.number); return true; }
        if (e.kind == GridExpr::Name) {
            for (size_t i = 0; i < args.size() && i < most; ++i)
                if (args[i].name == e.name) { out += "a" + std::to_string(i); return true; }
            return false;
        }
        out += std::string("(") + (e.kind == GridExpr::Add ? "+" : e.kind == GridExpr::Sub ? "-" : e.kind == GridExpr::Mul ? "*" : "/") + " ";
        if (!gridText(*e.left, args, most, out)) return false;
        out += " ";
        if (!gridText(*e.right, args, most, out)) return false;
        out += ")";
        return true;
    }

}

void stateExtents(llvm::Function& fn, const MethodPtr& kernel) {
    auto stated = kernelExtents(kernel);
    auto params = kernel->getParameterList();
    std::vector<KernelArgument> args = kernelArguments(kernel, fn.getContext());
    // The stated grid, `cajeta.xpu.grid.<dimension>`, for the proof to work out as the kernel would.
    if (auto grid = kernelGrid(kernel))
        for (unsigned d = 0; d < 3; ++d) {
            std::string text;
            if (grid->dim[d] && gridText(*grid->dim[d], args, fn.arg_size(), text))
                fn.addFnAttr(std::string("cajeta.xpu.grid.") + "xyz"[d], text);
        }
    auto placeOf = [&](const std::string& n) -> int {
        for (size_t i = 0; i < args.size(); ++i)
            if (args[i].name == n) return (int) i;
        return -1;
    };
    const llvm::DataLayout& dl = fn.getParent()->getDataLayout();
    for (size_t p = 0; p < stated.size() && p < params.size(); ++p) {
        if (!stated[p]) continue;
        const int place = placeOf(params[p]->getName());
        if (place < 0 || !args[place].type || (size_t) place >= fn.arg_size()) continue;
        std::string text = std::to_string((uint64_t) std::max<uint64_t>(1, dl.getTypeAllocSize(args[place].type))) + ":";
        bool known = true;
        for (size_t t = 0; t < stated[p]->terms.size(); ++t) {
            const ExtentTerm& term = stated[p]->terms[t];
            text += (t ? ";" : "") + std::to_string(term.factor);
            for (const std::string& name : term.names) {
                const int at = placeOf(name);
                known = known && at >= 0 && (size_t) at < fn.arg_size();
                text += "," + std::to_string(at) + (at >= 0 && args[at].isSigned ? "s" : "u");
            }
        }
        if (known) fn.addFnAttr("cajeta.xpu.extent." + std::to_string(place), text);
    }
}

llvm::Value* statedBytes(llvm::Function& fn, unsigned argument, llvm::Instruction* at) {
    const std::string key = "cajeta.xpu.extent." + std::to_string(argument);
    if (!fn.hasFnAttribute(key)) return nullptr;
    llvm::StringRef text = fn.getFnAttribute(key).getValueAsString();
    auto [each, sum] = text.split(':');
    uint64_t elementBytes = 1;
    if (each.getAsInteger(10, elementBytes)) return nullptr;
    llvm::IRBuilder<> b(at);
    llvm::Type* i64 = b.getInt64Ty();
    llvm::Value* total = b.getInt64(0);
    llvm::SmallVector<llvm::StringRef, 8> terms;
    sum.split(terms, ';', -1, /*KeepEmpty=*/false);
    for (llvm::StringRef term : terms) {
        llvm::SmallVector<llvm::StringRef, 8> parts;
        term.split(parts, ',');
        int64_t factor = 0;
        if (parts.empty() || parts[0].getAsInteger(10, factor)) return nullptr;
        llvm::Value* product = b.getInt64((uint64_t) factor);
        for (size_t k = 1; k < parts.size(); ++k) {
            unsigned from = 0;
            const bool isSigned = parts[k].ends_with("s");
            if (parts[k].drop_back(1).getAsInteger(10, from) || from >= fn.arg_size()) return nullptr;
            llvm::Value* v = fn.getArg(from);
            if (!v->getType()->isIntegerTy()) return nullptr;
            if (v->getType() != i64) v = isSigned ? b.CreateSExt(v, i64) : b.CreateZExt(v, i64);
            product = b.CreateMul(product, v);
        }
        total = b.CreateAdd(total, product);
    }
    llvm::Value* elements = b.CreateBinaryIntrinsic(llvm::Intrinsic::smax, total, b.getInt64(0));
    return b.CreateMul(elements, b.getInt64(elementBytes), "stated.bytes");
}

namespace {

    // A grid dimension worked out on the host: its value, whether any step could not be worked out as the
    // kernel would, and the bits the kernel's own arithmetic has for it (0 for a number alone).
    struct Worked { llvm::Value* value; unsigned bits; };

    Worked workGrid(const GridExpr& e, llvm::IRBuilder<>& b, llvm::Value* argv, const std::vector<KernelArgument>& args,
                    llvm::Value*& bad) {
        llvm::Type* i64 = b.getInt64Ty();
        if (e.kind == GridExpr::Number) return {b.getInt64((uint64_t) e.number), 0};
        if (e.kind == GridExpr::Name) {
            for (size_t i = 0; i < args.size(); ++i) {
                if (args[i].name != e.name || !args[i].type) continue;
                llvm::Value* slot = b.CreateLoad(b.getPtrTy(), b.CreateConstInBoundsGEP1_32(b.getPtrTy(), argv, (unsigned) i));
                llvm::Value* v = b.CreateLoad(args[i].type, slot);
                const unsigned bits = v->getType()->getIntegerBitWidth();
                if (v->getType() != i64) v = args[i].isSigned ? b.CreateSExt(v, i64) : b.CreateZExt(v, i64);
                bad = b.CreateOr(bad, b.CreateICmpSLT(v, b.getInt64(0)));
                return {v, bits};
            }
            bad = b.getTrue();
            return {b.getInt64(0), 0};
        }
        Worked l = workGrid(*e.left, b, argv, args, bad), r = workGrid(*e.right, b, argv, args, bad);
        const unsigned bits = std::max<unsigned>(std::max(l.bits, r.bits), 32);
        llvm::Value* v = nullptr;
        auto checked = [&](llvm::Intrinsic::ID op) {
            llvm::Value* both = b.CreateBinaryIntrinsic(op, l.value, r.value);
            bad = b.CreateOr(bad, b.CreateExtractValue(both, 1));
            return b.CreateExtractValue(both, 0);
        };
        if (e.kind == GridExpr::Add) v = checked(llvm::Intrinsic::sadd_with_overflow);
        else if (e.kind == GridExpr::Sub) v = checked(llvm::Intrinsic::ssub_with_overflow);
        else if (e.kind == GridExpr::Mul) v = checked(llvm::Intrinsic::smul_with_overflow);
        else {
            llvm::Value* zero = b.CreateICmpEQ(r.value, b.getInt64(0));
            bad = b.CreateOr(bad, zero);
            v = b.CreateUDiv(l.value, b.CreateSelect(zero, b.getInt64(1), r.value));
        }
        // What the kernel works out in its own bits has to be this number, or the proof's reading is another's.
        bad = b.CreateOr(bad, b.CreateICmpSLT(v, b.getInt64(0)));
        if (bits < 64) bad = b.CreateOr(bad, b.CreateICmpUGT(v, b.getInt64((uint64_t(1) << bits) - 1)));
        return {v, bits};
    }

    // `i32 fn(ptr argv, ptr grid, ptr out)`: the first dimension whose stated grid the launch's passes, or -1.
    // `out` gets what was stated (-1 when it cannot be worked out), the grid passed, and the text as written.
    void emitGridCheck(const MethodPtr& kernel, const KernelGrid& grid, llvm::Module& host, const std::string& registered) {
        llvm::LLVMContext& ctx = host.getContext();
        llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
        llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
        llvm::PointerType* ptr = llvm::PointerType::getUnqual(ctx);
        const std::string name = "__cajeta_xpu_grid." + registered;
        if (host.getFunction(name)) return;
        std::vector<KernelArgument> args = kernelArguments(kernel, ctx);
        auto* fn = llvm::Function::Create(llvm::FunctionType::get(i32, {ptr, ptr, ptr}, false),
                                          llvm::GlobalValue::WeakODRLinkage, name, host);
        llvm::Value *argv = fn->getArg(0), *passed = fn->getArg(1), *out = fn->getArg(2);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", fn));
        for (unsigned d = 0; d < 3; ++d) {
            if (!grid.dim[d]) continue;
            llvm::Value* bad = b.getFalse();
            Worked stated = workGrid(*grid.dim[d], b, argv, args, bad);
            llvm::Value* launched = b.CreateLoad(i64, b.CreateConstInBoundsGEP1_32(i64, passed, d));
            llvm::Value* refused = b.CreateOr(bad, b.CreateICmpUGT(launched, stated.value));
            auto* tell = llvm::BasicBlock::Create(ctx, "refused", fn);
            auto* next = llvm::BasicBlock::Create(ctx, "held", fn);
            b.CreateCondBr(refused, tell, next);
            b.SetInsertPoint(tell);
            b.CreateStore(b.CreateSelect(bad, b.getInt64((uint64_t) -1), stated.value), out);
            b.CreateStore(launched, b.CreateConstInBoundsGEP1_32(i64, out, 1));
            b.CreateStore(b.CreateGlobalString(grid.text[d]), b.CreateConstInBoundsGEP1_32(i64, out, 2));
            b.CreateRet(b.getInt32(d));
            b.SetInsertPoint(next);
        }
        b.CreateRet(b.getInt32((uint32_t) -1));
        auto* ctor = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false),
                                            llvm::GlobalValue::InternalLinkage, "__cajeta_xpu_grid_ctor." + registered, host);
        llvm::IRBuilder<> c(llvm::BasicBlock::Create(ctx, "entry", ctor));
        llvm::FunctionCallee reg = host.getOrInsertFunction("__cajeta_xpu_register_kernel_grid",
                                                             llvm::Type::getVoidTy(ctx), ptr, ptr);
        c.CreateCall(reg, {c.CreateGlobalString(registered), fn});
        c.CreateRetVoid();
        llvm::appendToGlobalCtors(host, ctor, /*priority=*/65535);
    }

}

// `i32 fn(ptr argv, ptr lengths, ptr out)`: the place in argv of the first parameter whose extent its buffer
// cannot hold, or -1. `out` gets the extent (-1 when it does not fit 64 bits), the buffer's elements, and the
// parameter's name and the extent as written.
void emitExtentChecks(const std::vector<MethodPtr>& kernels, llvm::Module& host) {
    llvm::LLVMContext& ctx = host.getContext();
    llvm::Type* i64 = llvm::Type::getInt64Ty(ctx);
    llvm::Type* i32 = llvm::Type::getInt32Ty(ctx);
    llvm::PointerType* ptr = llvm::PointerType::getUnqual(ctx);
    const llvm::DataLayout& dl = host.getDataLayout();
    for (const MethodPtr& kernel : kernels) {
        if (!kernel) continue;
        if (auto owner = kernel->getModule(); owner && owner->getFlags().bounds == BoundsCheck::Off) continue;
        if (auto grid = kernelGrid(kernel)) emitGridCheck(kernel, *grid, host, kernelRegistryName(kernel));
        auto stated = kernelExtents(kernel);
        if (std::none_of(stated.begin(), stated.end(), [](const auto& e) { return e.has_value(); })) continue;
        const std::string registered = kernelRegistryName(kernel);
        const std::string name = "__cajeta_xpu_extents." + registered;
        if (host.getFunction(name)) continue;
        std::vector<KernelArgument> args = kernelArguments(kernel, ctx);
        auto placeOf = [&](const std::string& n) -> int {
            for (size_t i = 0; i < args.size(); ++i)
                if (args[i].name == n) return (int) i;
            return -1;
        };
        auto* fn = llvm::Function::Create(llvm::FunctionType::get(i32, {ptr, ptr, ptr}, false),
                                          llvm::GlobalValue::WeakODRLinkage, name, host);
        llvm::Value *argv = fn->getArg(0), *lengths = fn->getArg(1), *out = fn->getArg(2);
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(ctx, "entry", fn));
        auto params = kernel->getParameterList();
        for (size_t p = 0; p < stated.size() && p < params.size(); ++p) {
            if (!stated[p]) continue;
            const int place = placeOf(params[p]->getName());
            if (place < 0 || !args[place].type) continue;
            // The sum of products over the launch's own arguments, noting any step that leaves 64 bits.
            llvm::Value *total = b.getInt64(0), *left = b.getFalse();
            auto checked = [&](llvm::Intrinsic::ID op, llvm::Value* x, llvm::Value* y) {
                llvm::Value* both = b.CreateBinaryIntrinsic(op, x, y);
                left = b.CreateOr(left, b.CreateExtractValue(both, 1));
                return b.CreateExtractValue(both, 0);
            };
            for (const ExtentTerm& term : stated[p]->terms) {
                llvm::Value* product = b.getInt64((uint64_t) term.factor);
                for (const std::string& factor : term.names) {
                    const int at = placeOf(factor);
                    llvm::Value* slot = b.CreateLoad(ptr, b.CreateConstInBoundsGEP1_32(ptr, argv, (unsigned) at));
                    llvm::Value* v = b.CreateLoad(args[at].type, slot);
                    if (v->getType() != i64) v = args[at].isSigned ? b.CreateSExt(v, i64) : b.CreateZExt(v, i64);
                    // An unsigned 64-bit value past the signed range does not fit either.
                    else if (!args[at].isSigned) left = b.CreateOr(left, b.CreateICmpSLT(v, b.getInt64(0)));
                    product = checked(llvm::Intrinsic::smul_with_overflow, product, v);
                }
                total = checked(llvm::Intrinsic::sadd_with_overflow, total, product);
            }
            llvm::Value* extent = b.CreateSelect(left, b.getInt64((uint64_t) -1),
                                                 b.CreateBinaryIntrinsic(llvm::Intrinsic::smax, total, b.getInt64(0)));
            llvm::Value* bytes = b.CreateLoad(i64, b.CreateConstInBoundsGEP1_32(i64, lengths, (unsigned) place));
            llvm::Value* elements = b.CreateUDiv(bytes, b.getInt64(std::max<uint64_t>(1, dl.getTypeAllocSize(args[place].type))));
            llvm::Value* refused = b.CreateOr(left, b.CreateICmpSGT(extent, elements));
            auto* tell = llvm::BasicBlock::Create(ctx, "refused", fn);
            auto* next = llvm::BasicBlock::Create(ctx, "held", fn);
            b.CreateCondBr(refused, tell, next);
            b.SetInsertPoint(tell);
            b.CreateStore(extent, out);
            b.CreateStore(elements, b.CreateConstInBoundsGEP1_32(i64, out, 1));
            b.CreateStore(b.CreateGlobalString(params[p]->getName()), b.CreateConstInBoundsGEP1_32(i64, out, 2));
            b.CreateStore(b.CreateGlobalString(stated[p]->text), b.CreateConstInBoundsGEP1_32(i64, out, 3));
            b.CreateRet(b.getInt32((uint32_t) place));
            b.SetInsertPoint(next);
        }
        b.CreateRet(b.getInt32((uint32_t) -1));
        // Registered when the module loads, like the kernel itself.
        auto* ctor = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(ctx), false),
                                            llvm::GlobalValue::InternalLinkage, "__cajeta_xpu_extents_ctor." + registered, host);
        llvm::IRBuilder<> c(llvm::BasicBlock::Create(ctx, "entry", ctor));
        llvm::FunctionCallee reg = host.getOrInsertFunction("__cajeta_xpu_register_kernel_extents",
                                                             llvm::Type::getVoidTy(ctx), ptr, ptr);
        c.CreateCall(reg, {c.CreateGlobalString(registered), fn});
        c.CreateRetVoid();
        llvm::appendToGlobalCtors(host, ctor, /*priority=*/65535);
    }
}

void checkExtents(const std::vector<CajetaModulePtr>& modules) {
    for (auto& module : modules) {
        if (!module) continue;
        for (auto& method : module->getXpuMethods()) {
            if (!method) continue;
            for (auto& p : method->getParameterList())
                if (p) extentOf(method, p);
        }
        for (auto& [name, klass] : module->getStructures()) {
            if (!klass) continue;
            for (auto& [key, method] : klass->getMethods())
                if (method && method->findAnnotation(XpuAttr::Grid)) kernelGrid(method);
        }
    }
}

}
