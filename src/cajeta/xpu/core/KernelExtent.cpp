#include "KernelExtent.h"

#include "XpuAttributes.h"

#include "cajeta/error/Exception.h"
#include "cajeta/type/CajetaClass.h"
#include "cajeta/type/CajetaConstantType.h"

#include <algorithm>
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

    class Reader {
    public:
        explicit Reader(const std::string& text) : text(text) {}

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
                if (at < text.size() && (text[at] == '.' || text[at] == '('))
                    refuse("'" + name + "' is used as more than a name; an extent is names, whole numbers, + - * and ( )");
                return Sum{{{name}, 1}};
            }
            refuse(std::string("'") + text[at] + "' is not one of + - * ( )");
        }

        const std::string& text;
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
            sum = sumOf(parseExtent(text));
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

} // namespace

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

void checkExtents(const std::vector<CajetaModulePtr>& modules) {
    for (auto& module : modules) {
        if (!module) continue;
        for (auto& method : module->getXpuMethods()) {
            if (!method) continue;
            for (auto& p : method->getParameterList())
                if (p) extentOf(method, p);
        }
    }
}

}
