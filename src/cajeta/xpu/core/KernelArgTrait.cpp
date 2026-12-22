// KernelArg admissibility — see header for the trait.

#include <set>
#include "KernelArgTrait.h"
#include "XpuAttributes.h"

#include "../../type/CajetaType.h"
#include "../../type/CajetaClass.h"
#include "../../type/CajetaArray.h"
#include "../../method/Method.h"
#include "../../error/Exception.h"

#include <sstream>

namespace cajeta {
namespace xpu {

namespace {

/// Prefix match, so both the plain template and its instantiations admit.
bool isBufferInstantiation(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.xpu.KernelBuffer";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}

/// The texture types are templated on their texel scalar, so a canonical is
/// either bare (default-filled) or `<...>`; Sampler and Image2D are not.
bool isTextureCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.gfx.Texture2D";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}
bool isTexture3DCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.gfx.Texture3D";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}
bool isTexture1DCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.gfx.Texture1D";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}
bool isTexture2DArrayCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.gfx.Texture2DArray";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}
bool isTextureCubeCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.gfx.TextureCube";
    if (canonical.size() < kPrefix.size()) return false;
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    if (canonical.size() == kPrefix.size()) return true;
    return canonical[kPrefix.size()] == '<';
}
bool isSamplerCanonical(const std::string& canonical) {
    return canonical == "cajeta.gfx.Sampler";
}
bool isImageCanonical(const std::string& canonical) {
    return canonical == "cajeta.xpu.Image2D";
}
/// A descriptor-bound BVH handle, and an admissible kernel argument.
bool isAccelStructCanonical(const std::string& canonical) {
    return canonical == "cajeta.xpu.AccelerationStructure";
}
bool isRayQueryCanonical(const std::string& canonical) {
    return canonical == "cajeta.xpu.RayQuery";
}
/// A device-only kernel-local, never an argument; parameterized, so prefix-matched.
bool isCooperativeMatrixCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.xpu.CooperativeMatrix";
    return canonical.compare(0, kPrefix.size(), kPrefix) == 0;
}
/// A wave-distributed column vector; a device-only kernel-local built by a
/// WaveVector factory, never an argument. Parameterized, so prefix-matched.
bool isWaveVectorCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.xpu.WaveVector";
    return canonical.compare(0, kPrefix.size(), kPrefix) == 0;
}
/// The author-facing cooperative fragment; also a device-only kernel-local.
bool isTileCanonical(const std::string& canonical) {
    static const std::string kPrefix = "cajeta.xpu.Tile";
    if (canonical.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    // Exactly the class or its `<...>`, never a longer name starting "Tile".
    return canonical.size() == kPrefix.size()
        || canonical[kPrefix.size()] == '<';
}

/// Does `klass`'s implemented-interfaces list contain cajeta.xpu.KernelArg?
bool implementsKernelArg(const std::shared_ptr<CajetaClass>& klass) {
    if (!klass) return false;
    for (auto& iface : klass->getImplementedInterfaces()) {
        if (!iface) continue;
        if (iface->toCanonical() == "cajeta.xpu.KernelArg") {
            return true;
        }
    }
    return false;
}

bool fieldlessClass(const CajetaTypePtr& type, std::set<const CajetaClass*>& seen);

/// Whether a class may be held by value in another piece: final, and not the stdlib's.
bool isHeldPieceClass(const std::shared_ptr<CajetaClass>& klass) {
    if (!klass || klass->isInterface()) return false;
    if (klass->getModifiers().find(FINAL) == klass->getModifiers().end()) return false;
    return klass->toCanonical().rfind("cajeta.", 0) != 0;
}

/// A non-interface, non-Buffer class with no inherited fields whose instance fields are primitives,
/// nested @ValueType PODs or pieces held by value, with at least one scalar among them. Marshalling
/// strips an ordinary class's vtable word, so it does not affect admissibility.
bool podStruct(const std::shared_ptr<CajetaClass>& klass, std::set<const CajetaClass*>& seen) {
    if (!klass) return false;
    if (klass->isInterface()) return false;
    if (isBufferInstantiation(klass->toCanonical())) return false;
    if (klass->countInheritedFields() != 0) return false;  // no inheritance v1
    if (!seen.insert(klass.get()).second) return false;
    bool carries = false;
    for (auto& prop : klass->getPropertyList()) {
        if (!prop || prop->isStatic()) continue;
        auto ft = prop->getType();
        if (!ft) return false;
        if (ft->getTypeFlags() & PRIMITIVE_FLAG) { carries = true; continue; }
        auto held = std::dynamic_pointer_cast<CajetaClass>(ft);
        std::set<const CajetaClass*> inner = seen;
        // A value-type field is still flat by-value POD all the way down.
        if (ft->getTypeFlags() & VALUE_TYPE_FLAG) {
            if (podStruct(held, inner)) { carries = true; continue; }
            return false;
        }
        // A piece this one holds goes by value inside it; it must be final, so no subclass is cut short.
        if (!isHeldPieceClass(held)) return false;
        if (fieldlessClass(ft, inner)) continue;
        inner = seen;
        if (podStruct(held, inner)) { carries = true; continue; }
        return false;
    }
    return carries;
}

bool isPodStruct(const std::shared_ptr<CajetaClass>& klass) {
    std::set<const CajetaClass*> seen;
    return podStruct(klass, seen);
}

/// {@link isFieldlessClassType} with the classes already entered, so a class that reaches itself is not one.
bool fieldlessClass(const CajetaTypePtr& type, std::set<const CajetaClass*>& seen) {
    auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
    if (!klass || klass->isInterface() || klass->isTemplate() || klass->isPlaceholder()) return false;
    if (type->getTypeFlags() & (PRIMITIVE_FLAG | ENUM_FLAG | VALUE_TYPE_FLAG)) return false;
    // The stdlib's own parameter kinds (fragments, shared panels, resources) are never pieces.
    if (klass->toCanonical().rfind("cajeta.", 0) == 0) return false;
    if (klass->countInheritedFields() != 0) return false;
    if (!seen.insert(klass.get()).second) return false;
    for (auto& prop : klass->getPropertyList()) {
        if (!prop || prop->isStatic()) continue;
        if (!isHeldPieceClass(std::dynamic_pointer_cast<CajetaClass>(prop->getType()))) return false;
        if (!fieldlessClass(prop->getType(), seen)) return false;
    }
    return true;
}

} // namespace

bool isKernelArgAdmissible(const CajetaTypePtr& type) {
    if (!type) return false;

    if (type->getTypeFlags() & PRIMITIVE_FLAG) return true;

    // An array is admissible exactly when its element type is.
    auto array = std::dynamic_pointer_cast<CajetaArray>(type);
    if (array) {
        return isKernelArgAdmissible(array->getElementType());
    }

    auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
    if (klass) {
        const std::string canonical = type->toCanonical();
        if (isBufferInstantiation(canonical)) return true;
        // Matched by name BEFORE the POD-struct check: Sampler is structurally
        // a POD, but must take the sampler-descriptor path instead.
        if (isTextureCanonical(canonical)) return true;
        if (isTexture3DCanonical(canonical)) return true;
        if (isTexture1DCanonical(canonical)) return true;
        if (isTexture2DArrayCanonical(canonical)) return true;
        if (isTextureCubeCanonical(canonical)) return true;
        if (isImageCanonical(canonical)) return true;
        if (isSamplerCanonical(canonical)) return true;
        if (isAccelStructCanonical(canonical)) return true;
        if (isPodStruct(klass)) return true;
        if (isFieldlessClassType(type)) return true;
        // `implements KernelArg` still requires a by-value POD: it is the only
        // shape the marshaller lowers, and a non-POD would be silently dropped.
        if (implementsKernelArg(klass) && isPodStruct(klass)) return true;
    }

    return false;
}

bool isFieldlessClassType(const CajetaTypePtr& type) {
    std::set<const CajetaClass*> seen;
    return fieldlessClass(type, seen);
}

bool isHeldPodPieceType(const CajetaTypePtr& type) {
    if (!type || (type->getTypeFlags() & (PRIMITIVE_FLAG | VALUE_TYPE_FLAG))) return false;
    auto klass = std::dynamic_pointer_cast<CajetaClass>(type);
    return isHeldPieceClass(klass) && isPodStruct(klass);
}

bool isPodStructType(const CajetaTypePtr& type) {
    if (!type) return false;
    // Sampler matches isPodStruct structurally (primitive fields, no
    // inheritance) but is NOT a by-value POD arg — it is a sampler descriptor.
    if (isSamplerCanonical(type->toCanonical())) return false;
    return isPodStruct(std::dynamic_pointer_cast<CajetaClass>(type));
}

bool isTextureType(const CajetaTypePtr& type) {
    return type && isTextureCanonical(type->toCanonical());
}

bool isTexture3DType(const CajetaTypePtr& type) {
    return type && isTexture3DCanonical(type->toCanonical());
}

bool isTexture1DType(const CajetaTypePtr& type) {
    return type && isTexture1DCanonical(type->toCanonical());
}

bool isTexture2DArrayType(const CajetaTypePtr& type) {
    return type && isTexture2DArrayCanonical(type->toCanonical());
}

bool isTextureCubeType(const CajetaTypePtr& type) {
    return type && isTextureCubeCanonical(type->toCanonical());
}

bool isSamplerType(const CajetaTypePtr& type) {
    return type && isSamplerCanonical(type->toCanonical());
}

bool isImageType(const CajetaTypePtr& type) {
    return type && isImageCanonical(type->toCanonical());
}

bool isAccelStructType(const CajetaTypePtr& type) {
    return type && isAccelStructCanonical(type->toCanonical());
}

bool isDeviceResourceType(const CajetaTypePtr& type) {
    if (!type) return false;
    const std::string c = type->toCanonical();
    auto starts = [&](const std::string& p) { return c.compare(0, p.size(), p) == 0; };
    // A fragment or a shared panel as a @Device helper's parameter (the
    // caller's, by reference) is device memory too: the helper's host copy
    // is a stub, as a buffer-taking helper's is.
    return isBufferInstantiation(c) || isImageCanonical(c) || isSamplerCanonical(c)
        || isAccelStructCanonical(c) || isTextureCanonical(c)
        || isTexture3DCanonical(c) || isTexture1DCanonical(c)
        || isTexture2DArrayCanonical(c) || isTextureCubeCanonical(c)
        || isCooperativeMatrixCanonical(c) || isTileCanonical(c)
        || starts("cajeta.xpu.Shared<") || starts("cajeta.xpu.Swizzled<")
        || starts("cajeta.xpu.BlockPadded<");
}

bool isRayQueryType(const CajetaTypePtr& type) {
    return type && isRayQueryCanonical(type->toCanonical());
}

bool isCooperativeMatrixType(const CajetaTypePtr& type) {
    return type && isCooperativeMatrixCanonical(type->toCanonical());
}

bool isTileType(const CajetaTypePtr& type) {
    return type && isTileCanonical(type->toCanonical());
}

bool isWaveVectorType(const CajetaTypePtr& type) {
    return type && isWaveVectorCanonical(type->toCanonical());
}

void validateKernelParams(const MethodPtr& method) {
    if (!method) return;
    if (!isKernel(*method)) return;

    for (auto& param : method->getParameterList()) {
        if (!param) continue;
        // @Kernel methods must be static, but that check is separate and the
        // list may already carry `this` from method-shape post-processing.
        if (param->getName() == "this") continue;

        auto t = param->getType();
        if (!isKernelArgAdmissible(t)) {
            std::ostringstream msg;
            msg << "@Kernel parameter '" << param->getName()
                << "' has type '"
                << (t ? t->toCanonical() : std::string("<unknown>"))
                << "' which is not admissible as a kernel argument. "
                << "Admissible types: primitives, "
                << "cajeta.xpu.KernelBuffer<T>, cajeta.gfx.Texture2D, "
                << "cajeta.xpu.Image2D, cajeta.gfx.Sampler, "
                << "cajeta.xpu.AccelerationStructure, POD structs (a class with "
                << "only primitive fields and no inheritance), or any type "
                << "that implements cajeta.xpu.KernelArg.";
            throw cajeta::Exception(msg.str(), "XPU-K01");
        }
    }
}

} // namespace xpu
} // namespace cajeta
