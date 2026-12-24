#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "nox/ast.hpp"
#include "nox/host.hpp"
#include "nox/source.hpp"

namespace nox {

enum class TypeKind {
    Error,     // Poison type to suppress cascading errors
    Void,
    Int,
    Float,
    Bool,
    String,
    Struct,    // Value type
    Class,     // Reference type (covers `class` and `component`)
    Interface, // Polymorphic interface contract
    Enum,      // Algebraic enum type
    List,      // Homogeneous dynamic list `[T]` / `List<T>`
    Map,       // Key-value map `Map<K, V>` / `[K]V`
    Range,     // Integer range `start..end`
    Optional,  // Optional value `T?` (value or `none`)
    None,      // Untyped `none` literal (assignable to any `T?`)
    Func,      // First-class function / closure `(T1, T2) -> R`
    Weak,      // Non-owning weak reference `Weak<T>`
};

struct Type {
    TypeKind kind = TypeKind::Void;
    std::string name;         // Struct / Class / Interface / Enum name, or "[T]" / "Map<K, V>"
    std::string key_type;     // Populated for Map (empty = unconstrained empty `map {}`)
    std::string element_type; // Populated for List or Map value type
    std::vector<Type> func_params{};       // Populated for Func
    std::shared_ptr<Type> func_return{};   // Populated for Func

    [[nodiscard]] bool is_error() const noexcept { return kind == TypeKind::Error; }
    [[nodiscard]] bool is_void() const noexcept { return kind == TypeKind::Void; }
    [[nodiscard]] bool is_number() const noexcept { return kind == TypeKind::Int || kind == TypeKind::Float; }
    [[nodiscard]] bool is_user_type() const noexcept { return kind == TypeKind::Struct || kind == TypeKind::Class; }

    [[nodiscard]] bool operator==(const Type& other) const noexcept {
        if (kind != other.kind || name != other.name ||
            key_type != other.key_type || element_type != other.element_type) {
            return false;
        }
        if (kind == TypeKind::Func) {
            if (func_params != other.func_params) return false;
            const bool a = (func_return != nullptr);
            const bool b = (other.func_return != nullptr);
            if (a != b) return false;
            return !a || (*func_return == *other.func_return);
        }
        return true;
    }

    [[nodiscard]] std::string to_string() const;

    static Type make_error() { return Type{TypeKind::Error, "<error>", {}, {}}; }
    static Type make_void() { return Type{TypeKind::Void, "void", {}, {}}; }
    static Type make_int() { return Type{TypeKind::Int, "int", {}, {}}; }
    static Type make_float() { return Type{TypeKind::Float, "float", {}, {}}; }
    static Type make_bool() { return Type{TypeKind::Bool, "bool", {}, {}}; }
    static Type make_string() { return Type{TypeKind::String, "string", {}, {}}; }
    static Type make_struct(std::string n) { return Type{TypeKind::Struct, std::move(n), {}, {}}; }
    static Type make_class(std::string n) { return Type{TypeKind::Class, std::move(n), {}, {}}; }
    static Type make_interface(std::string n) { return Type{TypeKind::Interface, std::move(n), {}, {}}; }
    static Type make_enum(std::string n) { return Type{TypeKind::Enum, std::move(n), {}, {}}; }
    static Type make_list(std::string elem) {
        std::string label = elem.empty() ? "[any]" : "[" + elem + "]";
        return Type{TypeKind::List, std::move(label), {}, std::move(elem)};
    }
    static Type make_map(std::string k, std::string v) {
        std::string label = (k.empty() || v.empty()) ? "Map<any, any>" : ("Map<" + k + ", " + v + ">");
        return Type{TypeKind::Map, std::move(label), std::move(k), std::move(v)};
    }
    static Type make_range() { return Type{TypeKind::Range, "range", {}, {}}; }
    static Type make_none() { return Type{TypeKind::None, "none", {}, {}}; }
    static Type make_optional(std::string inner) {
        std::string label = inner + "?";
        return Type{TypeKind::Optional, std::move(label), {}, std::move(inner), {}, {}};
    }
    static Type make_func(std::vector<Type> params, Type ret) {
        std::string label = "(";
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (i > 0) label += ", ";
            label += params[i].to_string();
        }
        label += ") -> " + ret.to_string();
        return Type{TypeKind::Func, std::move(label), {}, {}, std::move(params), std::make_shared<Type>(std::move(ret))};
    }
    static Type make_weak(std::string target) {
        std::string label = "Weak<" + target + ">";
        return Type{TypeKind::Weak, std::move(label), {}, std::move(target), {}, {}};
    }
};

struct FieldInfo {
    std::string name;
    Type type;
    bool is_mutable = true;
    bool has_default = false;
    std::vector<std::string> attributes;
    std::unordered_map<std::string, std::string> export_meta;
};

struct SignalInfo {
    std::string name;
    std::vector<Type> param_types;
};

struct FunctionSig {
    std::string name;
    std::vector<Type> param_types;
    std::size_t required_params = 0; // count of parameters without default values
    Type return_type = Type::make_void();
    bool decides = false;
    bool suspends = false;
    bool transacts = false;
};

struct TypeDefInfo {
    TypeKind kind = TypeKind::Struct;
    std::string name;
    bool is_persistable = false;
    bool is_host_type = false;
    std::vector<std::string> implemented_interfaces;
    std::vector<FieldInfo> fields;
    std::unordered_map<std::string, std::size_t> field_indices;
    std::unordered_map<std::string, SignalInfo> signals;
    std::unordered_map<std::string, FunctionSig> methods;
};

struct EnumInfo {
    std::vector<std::string> variants;
    std::unordered_map<std::string, std::vector<Type>> payloads;
};

/// Static semantic analyzer and type checker for NoxLang.
/// Validates types, mutability, structs/classes, methods, signals, host bindings,
/// and Verse-style `<decides>` & `<suspends>` effects before execution.
class TypeChecker {
public:
    TypeChecker();

    /// Register all native C++ functions from a HostRegistry so calls are type-checked.
    void register_host(const HostRegistry& host);

    /// Type-check an entire program. Returns true if no type/semantic errors were found.
    bool check(const Program& program, DiagnosticEngine& diagnostics);

    [[nodiscard]] const TypeDefInfo* lookup_type_def(const std::string& name) const;

private:
    struct VarSymbol {
        Type type;
        bool is_mutable = false;
        bool track_unused = false;
        bool used = false;
        bool mutated = false;
        SourceSpan decl_span{};
    };

    struct Scope {
        std::unordered_map<std::string, VarSymbol> vars;
    };

    void push_scope();
    void pop_scope(DiagnosticEngine* diag = nullptr);
    void define_var(
        const std::string& name,
        Type type,
        bool is_mutable,
        SourceSpan decl_span = {},
        bool track_unused = false
    );
    [[nodiscard]] const VarSymbol* lookup_var(const std::string& name) const;
    [[nodiscard]] VarSymbol* lookup_var_mut(const std::string& name);

    [[nodiscard]] Type resolve_type_name(std::string_view name, SourceSpan span, DiagnosticEngine* diag) const;
    [[nodiscard]] Type resolve_type_expr(const TypeExpr& type_expr, DiagnosticEngine& diag);
    [[nodiscard]] bool is_assignable(const Type& target, const Type& value) const noexcept;

    void register_type_decl(const TypeDeclStmt& decl, DiagnosticEngine& diag);
    void populate_type_members(const TypeDeclStmt& decl, DiagnosticEngine& diag);
    void register_func_decl(const FuncDeclStmt& decl, DiagnosticEngine& diag);

    void check_type_bodies(const TypeDeclStmt& decl, DiagnosticEngine& diag);
    void check_func_body(const FuncDeclStmt& decl, const Type* self_type, bool self_mutable, DiagnosticEngine& diag);
    Type check_block(const BlockExpr& block, DiagnosticEngine& diag);
    void check_stmt(const Stmt& stmt, DiagnosticEngine& diag);
    Type check_expr(const Expr& expr, DiagnosticEngine& diag, bool allow_failable_call = false);
    Type check_call(const CallExpr& call, SourceSpan span, DiagnosticEngine& diag, bool allow_failable_call);
    Type check_method_call(const Type& receiver, const std::string& method_name, const std::vector<ExprPtr>& args, SourceSpan span, DiagnosticEngine& diag, bool allow_failable_call);

    std::vector<Scope> scopes_;
    std::unordered_map<std::string, TypeDefInfo> type_defs_;
    std::unordered_map<std::string, std::unordered_map<std::string, FunctionSig>> interfaces_;
    std::unordered_map<std::string, EnumInfo> enums_;
    std::unordered_map<std::string, FunctionSig> functions_;
    std::vector<HostFunctionBinding> pending_host_bindings_;
    std::vector<HostTypeBinding> pending_host_types_;

    // Active checking context
    bool in_function_ = false;
    bool in_decides_ = false;
    bool in_suspends_ = false;
    int loop_depth_ = 0;
    Type expected_return_type_ = Type::make_void();
    std::optional<Type> current_self_type_;
    bool current_self_mutable_ = false;
};

} // namespace nox
