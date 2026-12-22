#pragma once

#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "nox/gc.hpp"

namespace nox {

class VM;

/// Generic C++ callback signature for host-provided native functions.
/// Engine-agnostic: any C++23 application or game engine (e.g. Noxiouse, SDL, custom)
/// can expose functions into NoxLang through this interface.
using HostCallback = std::function<VMValue(VM&, std::span<const VMValue>)>;

/// Generic C++ callback signature for native methods/properties on host-registered object handles.
using HostMethodCallback = std::function<VMValue(VM&, ObjHostObject&, std::span<const VMValue>)>;

struct HostFunctionBinding {
    std::string name;
    std::vector<std::string> param_types;
    std::string return_type = "void";
    bool decides = false;
    bool suspends = false;
    HostCallback callback;
};

struct HostMethodBinding {
    std::string name;
    std::vector<std::string> param_types;
    std::string return_type = "void";
    bool decides = false;
    bool suspends = false;
    HostMethodCallback callback;
};

struct HostPropertyBinding {
    std::string name;
    std::string type_name;
    HostMethodCallback getter;
    HostMethodCallback setter; // optional (nullptr = read-only property)
};

struct HostTypeBinding {
    std::string name;
    std::unordered_map<std::string, HostMethodBinding> methods;
    std::unordered_map<std::string, HostPropertyBinding> properties;
};

/// Fluent builder for exposing a native C++ class or ECS handle type into NoxLang.
class HostTypeBuilder {
public:
    explicit HostTypeBuilder(HostTypeBinding& binding) noexcept : binding_(binding) {}

    HostTypeBuilder& method(
        std::string name,
        std::vector<std::string> param_types,
        std::string return_type,
        HostMethodCallback callback,
        bool decides = false,
        bool suspends = false
    ) {
        HostMethodBinding m{
            .name = name,
            .param_types = std::move(param_types),
            .return_type = std::move(return_type),
            .decides = decides,
            .suspends = suspends,
            .callback = std::move(callback),
        };
        binding_.methods[std::move(name)] = std::move(m);
        return *this;
    }

    HostTypeBuilder& property(
        std::string name,
        std::string type_name,
        HostMethodCallback getter,
        HostMethodCallback setter = nullptr
    ) {
        HostPropertyBinding p{
            .name = name,
            .type_name = std::move(type_name),
            .getter = std::move(getter),
            .setter = std::move(setter),
        };
        binding_.properties[std::move(name)] = std::move(p);
        return *this;
    }

private:
    HostTypeBinding& binding_;
};

/// Engine-agnostic registry of native C++ functions and object types exposed to both TypeChecker and VM.
class HostRegistry {
public:
    void bind(
        std::string name,
        std::vector<std::string> param_types,
        std::string return_type,
        HostCallback callback,
        bool decides = false,
        bool suspends = false
    ) {
        HostFunctionBinding b{
            .name = name,
            .param_types = std::move(param_types),
            .return_type = std::move(return_type),
            .decides = decides,
            .suspends = suspends,
            .callback = std::move(callback),
        };
        bindings_[std::move(name)] = std::move(b);
    }

    HostTypeBuilder register_type(std::string type_name) {
        auto& entry = types_[type_name];
        entry.name = std::move(type_name);
        return HostTypeBuilder{entry};
    }

    [[nodiscard]] const HostFunctionBinding* find(const std::string& name) const {
        if (auto it = bindings_.find(name); it != bindings_.end()) {
            return &it->second;
        }
        return nullptr;
    }

    [[nodiscard]] const HostTypeBinding* find_type(const std::string& name) const {
        if (auto it = types_.find(name); it != types_.end()) {
            return &it->second;
        }
        return nullptr;
    }

    [[nodiscard]] const std::unordered_map<std::string, HostFunctionBinding>& all() const noexcept {
        return bindings_;
    }

    [[nodiscard]] const std::unordered_map<std::string, HostTypeBinding>& all_types() const noexcept {
        return types_;
    }

private:
    std::unordered_map<std::string, HostFunctionBinding> bindings_;
    std::unordered_map<std::string, HostTypeBinding> types_;
};

} // namespace nox
