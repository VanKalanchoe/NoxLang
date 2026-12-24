#include "nox/sema.hpp"

#include <algorithm>
#include <format>
#include <variant>

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

bool has_effect(const std::vector<std::string>& effects, std::string_view target) {
    return std::any_of(effects.begin(), effects.end(), [&](const std::string& e) { return e == target; });
}

bool is_failable_call_expr(
    const Expr& expr,
    const std::unordered_map<std::string, FunctionSig>& functions,
    const std::unordered_map<std::string, TypeDefInfo>& type_defs,
    const Type* receiver_type
) {
    const auto* call = std::get_if<CallExpr>(&expr.node);
    if (!call) {
        return false;
    }
    if (const auto* ident = std::get_if<IdentifierExpr>(&call->callee->node)) {
        if (ident->name == "from_json") {
            return true;
        }
        if (auto it = functions.find(ident->name); it != functions.end()) {
            return it->second.decides;
        }
    }
    if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
        if (receiver_type && receiver_type->kind == TypeKind::Map && mem->member == "get") {
            return true; // Verse-style failable map lookup!
        }
        if (receiver_type && receiver_type->is_user_type()) {
            if (auto tit = type_defs.find(receiver_type->name); tit != type_defs.end()) {
                if (auto mit = tit->second.methods.find(mem->member); mit != tit->second.methods.end()) {
                    return mit->second.decides;
                }
            }
        }
    }
    return false;
}

} // namespace

std::string Type::to_string() const {
    switch (kind) {
        case TypeKind::Error: return "<error>";
        case TypeKind::Void: return "void";
        case TypeKind::Int: return "int";
        case TypeKind::Float: return "float";
        case TypeKind::Bool: return "bool";
        case TypeKind::String: return "string";
        case TypeKind::Struct:
        case TypeKind::Class:
        case TypeKind::Interface:
        case TypeKind::Enum:
        case TypeKind::List:
        case TypeKind::Map:
        case TypeKind::Range:
        case TypeKind::Optional:
        case TypeKind::None:
        case TypeKind::Func:
        case TypeKind::Weak:
            return name;
    }
    return "<unknown>";
}

TypeChecker::TypeChecker() {
    push_scope(); // Global scope
}

void TypeChecker::register_host(const HostRegistry& host) {
    for (const auto& [_, binding] : host.all()) {
        pending_host_bindings_.push_back(binding);
    }
    for (const auto& [_, tbinding] : host.all_types()) {
        pending_host_types_.push_back(tbinding);
    }
}

void TypeChecker::push_scope() {
    scopes_.emplace_back();
}

void TypeChecker::pop_scope(DiagnosticEngine* diag) {
    if (scopes_.size() > 1) {
        if (diag) {
            for (const auto& [name, sym] : scopes_.back().vars) {
                if (!sym.track_unused || name.empty() || name[0] == '_') continue;
                if (!sym.used) {
                    diag->warning(
                        sym.decl_span,
                        std::format("unused variable `{}`", name),
                        std::format("prefix with `_{}` or remove it", name)
                    );
                } else if (sym.is_mutable && !sym.mutated) {
                    diag->warning(
                        sym.decl_span,
                        std::format("variable `{}` is declared `var` but never mutated", name),
                        "change `var` to `let`"
                    );
                }
            }
        }
        scopes_.pop_back();
    }
}

void TypeChecker::define_var(
    const std::string& name,
    Type type,
    bool is_mutable,
    SourceSpan decl_span,
    bool track_unused
) {
    scopes_.back().vars[name] = VarSymbol{
        .type = std::move(type),
        .is_mutable = is_mutable,
        .track_unused = track_unused,
        .used = false,
        .mutated = false,
        .decl_span = decl_span,
    };
}

const TypeChecker::VarSymbol* TypeChecker::lookup_var(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        if (auto found = it->vars.find(name); found != it->vars.end()) {
            return &found->second;
        }
    }
    return nullptr;
}

TypeChecker::VarSymbol* TypeChecker::lookup_var_mut(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        if (auto found = it->vars.find(name); found != it->vars.end()) {
            return &found->second;
        }
    }
    return nullptr;
}

const TypeDefInfo* TypeChecker::lookup_type_def(const std::string& name) const {
    if (auto it = type_defs_.find(name); it != type_defs_.end()) {
        return &it->second;
    }
    return nullptr;
}

Type TypeChecker::resolve_type_name(std::string_view name, SourceSpan span, DiagnosticEngine* diag) const {
    if (!name.empty() && name.back() == '?') {
        Type inner = resolve_type_name(name.substr(0, name.size() - 1), span, diag);
        return inner.is_error() ? Type::make_error() : Type::make_optional(inner.to_string());
    }
    if (name == "int") return Type::make_int();
    if (name == "float") return Type::make_float();
    if (name == "bool") return Type::make_bool();
    if (name == "string") return Type::make_string();
    if (name == "void" || name.empty()) return Type::make_void();

    if (name.size() > 2 && name.front() == '[' && name.back() == ']') {
        std::string elem(name.substr(1, name.size() - 2));
        Type resolved = resolve_type_name(elem, span, diag);
        return resolved.is_error() ? Type::make_error() : Type::make_list(resolved.to_string());
    }

    if (name.size() > 6 && name.starts_with("Weak<") && name.back() == '>') {
        std::string inner(name.substr(5, name.size() - 6));
        Type resolved = resolve_type_name(inner, span, diag);
        return resolved.is_error() ? Type::make_error() : Type::make_weak(resolved.name);
    }

    if (auto it = type_defs_.find(std::string(name)); it != type_defs_.end()) {
        return it->second.kind == TypeKind::Struct
            ? Type::make_struct(it->second.name)
            : Type::make_class(it->second.name);
    }

    if (enums_.contains(std::string(name))) {
        return Type::make_enum(std::string(name));
    }

    if (interfaces_.contains(std::string(name))) {
        return Type::make_interface(std::string(name));
    }

    if (diag) {
        diag->error(span, std::format("unknown type `{}`", name));
    }
    return Type::make_error();
}

Type TypeChecker::resolve_type_expr(const TypeExpr& type_expr, DiagnosticEngine& diag) {
    Type base = Type::make_error();
    if (type_expr.is_func) {
        std::vector<Type> ptypes;
        ptypes.reserve(type_expr.param_types.size());
        for (const auto& pt : type_expr.param_types) {
            Type resolved = resolve_type_expr(pt, diag);
            if (resolved.is_error()) return Type::make_error();
            ptypes.push_back(std::move(resolved));
        }
        Type ret = type_expr.func_return_type
            ? resolve_type_expr(*type_expr.func_return_type, diag)
            : Type::make_void();
        if (ret.is_error()) return Type::make_error();
        base = Type::make_func(std::move(ptypes), std::move(ret));
    } else if (type_expr.is_list) {
        Type elem = resolve_type_name(type_expr.element_type, type_expr.span, &diag);
        base = elem.is_error() ? Type::make_error() : Type::make_list(elem.to_string());
    } else if (type_expr.is_weak) {
        Type target = resolve_type_name(type_expr.element_type, type_expr.span, &diag);
        if (target.is_error()) return Type::make_error();
        if (target.kind != TypeKind::Class) {
            diag.error(
                type_expr.span,
                std::format("`Weak<{}>` requires a reference `class` or `component` type", target.to_string()),
                "value types (`struct`, `int`, `string`) cannot be weakly referenced"
            );
            return Type::make_error();
        }
        base = Type::make_weak(target.name);
    } else if (type_expr.is_map) {
        Type kt = resolve_type_name(type_expr.key_type, type_expr.span, &diag);
        Type vt = resolve_type_name(type_expr.element_type, type_expr.span, &diag);
        if (kt.is_error() || vt.is_error()) return Type::make_error();
        base = Type::make_map(kt.to_string(), vt.to_string());
    } else {
        base = resolve_type_name(type_expr.name, type_expr.span, &diag);
    }
    if (base.is_error()) return base;
    return type_expr.optional ? Type::make_optional(base.to_string()) : base;
}

bool TypeChecker::is_assignable(const Type& target, const Type& value) const noexcept {
    if (target.is_error() || value.is_error()) {
        return true;
    }
    if (target == value) {
        return true;
    }
    if (target.kind == TypeKind::Optional) {
        if (value.kind == TypeKind::None) {
            return true;
        }
        Type target_inner = resolve_type_name(target.element_type, SourceSpan{}, nullptr);
        if (value.kind == TypeKind::Optional) {
            Type val_inner = resolve_type_name(value.element_type, SourceSpan{}, nullptr);
            return is_assignable(target_inner, val_inner);
        }
        // Implicit lifting: `T` -> `T?`
        return is_assignable(target_inner, value);
    }
    if (target.kind == TypeKind::Float && value.kind == TypeKind::Int) {
        return true;
    }
    // Empty list `[]` -> any `[T]`
    if (target.kind == TypeKind::List && value.kind == TypeKind::List && value.element_type.empty()) {
        return true;
    }
    // Empty map `map {}` -> any `Map<K, V>`
    if (target.kind == TypeKind::Map && value.kind == TypeKind::Map && value.key_type.empty()) {
        return true;
    }
    // Polymorphic interface subtyping: `Hero` -> `Damageable`
    if (target.kind == TypeKind::Interface && value.is_user_type()) {
        if (const auto* tdef = lookup_type_def(value.name)) {
            return std::find(
                tdef->implemented_interfaces.begin(),
                tdef->implemented_interfaces.end(),
                target.name
            ) != tdef->implemented_interfaces.end();
        }
    }
    // Function type assignability: exact param count & compatible param/return types (void target accepts any return)
    if (target.kind == TypeKind::Func && value.kind == TypeKind::Func) {
        if (target.func_params.size() != value.func_params.size()) {
            return false;
        }
        for (std::size_t i = 0; i < target.func_params.size(); ++i) {
            if (!is_assignable(value.func_params[i], target.func_params[i])) {
                return false;
            }
        }
        const Type tret = target.func_return ? *target.func_return : Type::make_void();
        const Type vret = value.func_return ? *value.func_return : Type::make_void();
        if (tret.is_void()) return true;
        return is_assignable(tret, vret);
    }
    return false;
}

void TypeChecker::register_type_decl(const TypeDeclStmt& decl, DiagnosticEngine& diag) {
    if (type_defs_.contains(decl.name)) {
        diag.error(SourceSpan{}, std::format("duplicate type declaration `{}`", decl.name));
        return;
    }
    TypeDefInfo info;
    info.kind = (decl.kind == TypeDeclKind::Struct) ? TypeKind::Struct : TypeKind::Class;
    info.name = decl.name;
    info.is_persistable = has_effect(decl.attributes, "persistable");
    info.implemented_interfaces = decl.interfaces;
    type_defs_[decl.name] = std::move(info);
}

void TypeChecker::populate_type_members(const TypeDeclStmt& decl, DiagnosticEngine& diag) {
    auto it = type_defs_.find(decl.name);
    if (it == type_defs_.end()) {
        return;
    }
    TypeDefInfo& info = it->second;

    for (const auto& f : decl.fields) {
        if (info.field_indices.contains(f.name)) {
            diag.error(f.span, std::format("duplicate field `{}` in `{}`", f.name, decl.name));
            continue;
        }
        Type field_type = resolve_type_expr(f.type, diag);
        if (f.default_value) {
            Type def_type = check_expr(*f.default_value, diag);
            if (!is_assignable(field_type, def_type)) {
                diag.error(
                    f.default_value->span,
                    std::format(
                        "default value for field `{}` has type `{}`, expected `{}`",
                        f.name, def_type.to_string(), field_type.to_string()
                    )
                );
            }
        }
        info.field_indices[f.name] = info.fields.size();
        info.fields.push_back(FieldInfo{
            .name = f.name,
            .type = std::move(field_type),
            .is_mutable = f.is_mutable,
            .has_default = (f.default_value != nullptr),
            .attributes = f.attributes,
            .export_meta = f.export_meta,
        });
    }

    for (const auto& sig : decl.signals) {
        if (info.signals.contains(sig.name)) {
            diag.error(sig.span, std::format("duplicate signal `{}` in `{}`", sig.name, decl.name));
            continue;
        }
        SignalInfo sinfo;
        sinfo.name = sig.name;
        for (const auto& param : sig.params) {
            if (param.type) {
                sinfo.param_types.push_back(resolve_type_expr(*param.type, diag));
            } else {
                diag.error(param.span, std::format("signal parameter `{}` must have a type annotation", param.name));
                sinfo.param_types.push_back(Type::make_error());
            }
        }
        info.signals[sig.name] = std::move(sinfo);
    }

    for (const auto& m : decl.methods) {
        if (info.methods.contains(m.name)) {
            diag.error(m.span, std::format("duplicate method `{}` in `{}`", m.name, decl.name));
            continue;
        }
        FunctionSig fsig;
        fsig.name = m.name;
        fsig.transacts = has_effect(m.effects, "transacts");
        fsig.decides = has_effect(m.effects, "decides") || fsig.transacts;
        fsig.suspends = has_effect(m.effects, "suspends");
        fsig.required_params = 0;
        for (std::size_t pi = 0; pi < m.params.size(); ++pi) {
            const auto& p = m.params[pi];
            if (!p.default_value) fsig.required_params = pi + 1;
            if (!p.type) {
                diag.error(p.span, std::format("parameter `{}` must have a type annotation", p.name));
                fsig.param_types.push_back(Type::make_error());
            } else {
                fsig.param_types.push_back(resolve_type_expr(*p.type, diag));
            }
        }
        fsig.return_type = m.return_type ? resolve_type_expr(*m.return_type, diag) : Type::make_void();
        info.methods[m.name] = std::move(fsig);
    }

    // Verify interface conformance at compile time!
    for (const auto& iface_name : decl.interfaces) {
        auto iit = interfaces_.find(iface_name);
        if (iit == interfaces_.end()) {
            diag.error(SourceSpan{}, std::format("type `{}` references unknown interface `{}`", decl.name, iface_name));
            continue;
        }
        for (const auto& [req_name, req_sig] : iit->second) {
            auto mit = info.methods.find(req_name);
            if (mit == info.methods.end()) {
                diag.error(
                    SourceSpan{},
                    std::format("type `{}` does not implement required method `{}` from interface `{}`", decl.name, req_name, iface_name)
                );
                continue;
            }
            const FunctionSig& impl_sig = mit->second;
            if (impl_sig.param_types != req_sig.param_types ||
                impl_sig.return_type != req_sig.return_type ||
                impl_sig.decides != req_sig.decides ||
                impl_sig.suspends != req_sig.suspends) {
                diag.error(
                    SourceSpan{},
                    std::format("method `{}.{}` signature does not match interface `{}`", decl.name, req_name, iface_name)
                );
            }
        }
    }
}

void TypeChecker::register_func_decl(const FuncDeclStmt& decl, DiagnosticEngine& diag) {
    FunctionSig sig;
    sig.name = decl.name;
    sig.transacts = has_effect(decl.effects, "transacts");
    sig.decides = has_effect(decl.effects, "decides") || sig.transacts;
    sig.suspends = has_effect(decl.effects, "suspends");

    sig.required_params = 0;
    for (std::size_t pi = 0; pi < decl.params.size(); ++pi) {
        const auto& p = decl.params[pi];
        if (!p.default_value) sig.required_params = pi + 1;
        if (!p.type) {
            diag.error(p.span, std::format("parameter `{}` must have a type annotation", p.name));
            sig.param_types.push_back(Type::make_error());
        } else {
            sig.param_types.push_back(resolve_type_expr(*p.type, diag));
        }
    }
    sig.return_type = decl.return_type ? resolve_type_expr(*decl.return_type, diag) : Type::make_void();
    functions_[decl.name] = std::move(sig);
}

bool TypeChecker::check(const Program& program, DiagnosticEngine& diagnostics) {
    const std::size_t errors_before = diagnostics.error_count();

    // Pass 1: Register all user type names (`struct`, `class`, `component`, `interface`, `enum`)
    for (const auto& stmt : program.statements) {
        if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            register_type_decl(*tdecl, diagnostics);
        } else if (const auto* idecl = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
            if (interfaces_.contains(idecl->name) || type_defs_.contains(idecl->name)) {
                diagnostics.error(stmt->span, std::format("duplicate interface declaration `{}`", idecl->name));
            } else {
                interfaces_[idecl->name] = {};
            }
        } else if (const auto* edecl = std::get_if<EnumDeclStmt>(&stmt->node)) {
            if (enums_.contains(edecl->name) || type_defs_.contains(edecl->name)) {
                diagnostics.error(stmt->span, std::format("duplicate type/enum declaration `{}`", edecl->name));
            } else {
                EnumInfo einfo;
                einfo.variants = edecl->variants;
                enums_[edecl->name] = std::move(einfo);
            }
        }
    }

    // Populate interface method signatures before verifying class conformance
    for (const auto& stmt : program.statements) {
        if (const auto* idecl = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
            auto& mmap = interfaces_[idecl->name];
            for (const auto& m : idecl->methods) {
                FunctionSig sig;
                sig.name = m.name;
                sig.decides = has_effect(m.effects, "decides");
                sig.suspends = has_effect(m.effects, "suspends");
                sig.required_params = m.params.size();
                for (const auto& p : m.params) {
                    sig.param_types.push_back(p.type ? resolve_type_expr(*p.type, diagnostics) : Type::make_error());
                }
                sig.return_type = m.return_type ? resolve_type_expr(*m.return_type, diagnostics) : Type::make_void();
                mmap[m.name] = std::move(sig);
            }
        }
    }

    // Register host-provided native object types (e.g. Entity, Transform) before functions so signatures can use them
    for (const auto& ht : pending_host_types_) {
        if (!type_defs_.contains(ht.name)) {
            TypeDefInfo info;
            info.kind = TypeKind::Class;
            info.name = ht.name;
            info.is_host_type = true;
            type_defs_[ht.name] = std::move(info);
        }
    }
    for (const auto& ht : pending_host_types_) {
        TypeDefInfo& info = type_defs_[ht.name];
        for (const auto& [mname, mb] : ht.methods) {
            FunctionSig sig;
            sig.name = mb.name;
            sig.decides = mb.decides;
            sig.suspends = mb.suspends;
            sig.required_params = mb.param_types.size();
            for (const auto& pt : mb.param_types) {
                sig.param_types.push_back(resolve_type_name(pt, SourceSpan{}, &diagnostics));
            }
            sig.return_type = resolve_type_name(mb.return_type, SourceSpan{}, &diagnostics);
            info.methods[mname] = std::move(sig);
        }
        for (const auto& [pname, pb] : ht.properties) {
            info.field_indices[pname] = info.fields.size();
            info.fields.push_back(FieldInfo{
                .name = pname,
                .type = resolve_type_name(pb.type_name, SourceSpan{}, &diagnostics),
                .is_mutable = (pb.setter != nullptr),
                .has_default = true,
                .attributes = {},
                .export_meta = {},
            });
        }
    }

    // Register host-provided native functions now that user & host types are known
    for (const auto& hb : pending_host_bindings_) {
        FunctionSig sig;
        sig.name = hb.name;
        sig.decides = hb.decides;
        sig.suspends = hb.suspends;
        sig.required_params = hb.param_types.size();
        for (const auto& pt : hb.param_types) {
            sig.param_types.push_back(resolve_type_name(pt, SourceSpan{}, &diagnostics));
        }
        sig.return_type = resolve_type_name(hb.return_type, SourceSpan{}, &diagnostics);
        functions_[hb.name] = std::move(sig);
    }

    // Pass 2: Populate enum payload types, fields/signals/methods on types & register top-level function signatures
    for (const auto& stmt : program.statements) {
        if (const auto* edecl = std::get_if<EnumDeclStmt>(&stmt->node)) {
            auto& einfo = enums_[edecl->name];
            for (const auto& [vname, pexprs] : edecl->variant_payloads) {
                std::vector<Type> ptypes;
                ptypes.reserve(pexprs.size());
                for (const auto& pe : pexprs) {
                    ptypes.push_back(resolve_type_expr(pe, diagnostics));
                }
                einfo.payloads[vname] = std::move(ptypes);
            }
        } else if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            populate_type_members(*tdecl, diagnostics);
        } else if (const auto* fdecl = std::get_if<FuncDeclStmt>(&stmt->node)) {
            if (!fdecl->type_params.empty()) continue;
            register_func_decl(*fdecl, diagnostics);
        }
    }

    // Pass 2.5: Verify `@persistable` schema constraints (all fields must be deterministically serializable)
    auto check_persistable_type = [&](auto&& self, const Type& t, std::vector<std::string>& visiting, std::string& reason) -> bool {
        if (t.is_error()) return true;
        switch (t.kind) {
            case TypeKind::Int:
            case TypeKind::Float:
            case TypeKind::Bool:
            case TypeKind::String:
            case TypeKind::Enum:
                return true;
            case TypeKind::Optional: {
                Type inner = resolve_type_name(t.element_type, SourceSpan{}, nullptr);
                return self(self, inner, visiting, reason);
            }
            case TypeKind::List: {
                if (t.element_type.empty()) return true;
                Type inner = resolve_type_name(t.element_type, SourceSpan{}, nullptr);
                return self(self, inner, visiting, reason);
            }
            case TypeKind::Map: {
                if (!t.key_type.empty() && t.key_type != "string") {
                    reason = std::format("map keys must be `string`, got `{}`", t.key_type);
                    return false;
                }
                if (t.element_type.empty()) return true;
                Type val = resolve_type_name(t.element_type, SourceSpan{}, nullptr);
                return self(self, val, visiting, reason);
            }
            case TypeKind::Struct:
            case TypeKind::Class: {
                const auto* td = lookup_type_def(t.name);
                if (!td) return false;
                if (td->is_host_type) {
                    reason = std::format("native host type `{}` cannot be persisted", t.name);
                    return false;
                }
                if (!td->is_persistable) {
                    reason = std::format("referenced type `{}` is not marked `@persistable`", t.name);
                    return false;
                }
                if (std::find(visiting.begin(), visiting.end(), t.name) != visiting.end()) {
                    return true;
                }
                visiting.push_back(t.name);
                for (const auto& f : td->fields) {
                    if (!self(self, f.type, visiting, reason)) {
                        visiting.pop_back();
                        return false;
                    }
                }
                visiting.pop_back();
                return true;
            }
            case TypeKind::Weak:
                reason = std::format("weak reference `{}` cannot be persisted", t.to_string());
                return false;
            case TypeKind::Func:
                reason = std::format("function/closure `{}` cannot be persisted", t.to_string());
                return false;
            case TypeKind::Interface:
                reason = std::format("interface `{}` cannot be persisted directly", t.name);
                return false;
            default:
                reason = std::format("type `{}` is not persistable", t.to_string());
                return false;
        }
    };

    for (const auto& stmt : program.statements) {
        if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            const auto* info = lookup_type_def(tdecl->name);
            if (!info || !info->is_persistable) continue;
            for (std::size_t fi = 0; fi < info->fields.size(); ++fi) {
                std::vector<std::string> visiting{info->name};
                std::string reason;
                if (!check_persistable_type(check_persistable_type, info->fields[fi].type, visiting, reason)) {
                    const SourceSpan fspan = (fi < tdecl->fields.size()) ? tdecl->fields[fi].span : stmt->span;
                    diagnostics.error(
                        fspan,
                        std::format(
                            "field `{}.{}` is not valid in `@persistable` type: {}",
                            info->name, info->fields[fi].name, reason
                        ),
                        "only primitives, enums, `@persistable` types, optionals, lists, and `Map<string, V>` are allowed"
                    );
                }
            }
        }
    }

    // Pass 3: Check method bodies, function bodies, and top-level statements
    for (const auto& stmt : program.statements) {
        if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            check_type_bodies(*tdecl, diagnostics);
        } else if (const auto* fdecl = std::get_if<FuncDeclStmt>(&stmt->node)) {
            if (!fdecl->type_params.empty()) continue;
            check_func_body(*fdecl, nullptr, false, diagnostics);
        } else if (std::holds_alternative<EnumDeclStmt>(stmt->node) ||
                   std::holds_alternative<InterfaceDeclStmt>(stmt->node) ||
                   std::holds_alternative<ImportStmt>(stmt->node)) {
            continue;
        } else {
            check_stmt(*stmt, diagnostics);
        }
    }

    return diagnostics.error_count() == errors_before;
}

void TypeChecker::check_type_bodies(const TypeDeclStmt& decl, DiagnosticEngine& diag) {
    const Type self_type = (decl.kind == TypeDeclKind::Struct)
        ? Type::make_struct(decl.name)
        : Type::make_class(decl.name);
    const bool self_mutable = (decl.kind != TypeDeclKind::Struct);

    for (const auto& method : decl.methods) {
        check_func_body(method, &self_type, self_mutable, diag);
    }
}

void TypeChecker::check_func_body(
    const FuncDeclStmt& decl,
    const Type* self_type,
    bool self_mutable,
    DiagnosticEngine& diag
) {
    const bool prev_in_func = in_function_;
    const bool prev_in_decides = in_decides_;
    const bool prev_in_suspends = in_suspends_;
    const int prev_loop_depth = loop_depth_;
    const Type prev_ret = expected_return_type_;
    const auto prev_self = current_self_type_;
    const bool prev_self_mut = current_self_mutable_;

    in_function_ = true;
    in_decides_ = has_effect(decl.effects, "decides") || has_effect(decl.effects, "transacts");
    in_suspends_ = has_effect(decl.effects, "suspends");
    loop_depth_ = 0;
    expected_return_type_ = decl.return_type ? resolve_type_expr(*decl.return_type, diag) : Type::make_void();
    current_self_type_ = self_type ? std::optional<Type>(*self_type) : std::nullopt;
    current_self_mutable_ = self_mutable;

    push_scope();
    for (const auto& p : decl.params) {
        Type ptype = p.type ? resolve_type_expr(*p.type, diag) : Type::make_error();
        if (p.default_value) {
            Type dval_t = check_expr(*p.default_value, diag);
            if (!is_assignable(ptype, dval_t)) {
                diag.error(
                    p.default_value->span,
                    std::format(
                        "default value for parameter `{}` has type `{}`, expected `{}`",
                        p.name, dval_t.to_string(), ptype.to_string()
                    )
                );
            }
        }
        define_var(p.name, std::move(ptype), false);
    }

    Type body_type = check_block(decl.body, diag);

    if (!expected_return_type_.is_void() && !expected_return_type_.is_error()) {
        if (decl.body.tail_expr && !is_assignable(expected_return_type_, body_type)) {
            diag.error(
                decl.body.tail_expr->span,
                std::format(
                    "function `{}` returns `{}`, but body expression has type `{}`",
                    decl.name, expected_return_type_.to_string(), body_type.to_string()
                )
            );
        }
    }

    pop_scope();

    in_function_ = prev_in_func;
    in_decides_ = prev_in_decides;
    in_suspends_ = prev_in_suspends;
    loop_depth_ = prev_loop_depth;
    expected_return_type_ = prev_ret;
    current_self_type_ = prev_self;
    current_self_mutable_ = prev_self_mut;
}

Type TypeChecker::check_block(const BlockExpr& block, DiagnosticEngine& diag) {
    push_scope();
    bool terminated = false;
    bool warned_unreachable = false;
    for (const auto& stmt : block.statements) {
        if (terminated && !warned_unreachable) {
            diag.warning(
                stmt->span,
                "unreachable statement",
                "remove code after `return`, `break`, or `continue`"
            );
            warned_unreachable = true;
        }
        check_stmt(*stmt, diag);
        if (std::holds_alternative<ReturnStmt>(stmt->node) ||
            std::holds_alternative<BreakStmt>(stmt->node) ||
            std::holds_alternative<ContinueStmt>(stmt->node)) {
            terminated = true;
        }
    }
    Type result = Type::make_void();
    if (block.tail_expr) {
        if (terminated && !warned_unreachable) {
            diag.warning(
                block.tail_expr->span,
                "unreachable expression",
                "remove code after `return`, `break`, or `continue`"
            );
        }
        result = check_expr(*block.tail_expr, diag);
    }
    pop_scope(&diag);
    return result;
}

void TypeChecker::check_stmt(const Stmt& stmt, DiagnosticEngine& diag) {
    std::visit(
        Overloaded{
            [&](const ImportStmt&) {},
            [&](const InterfaceDeclStmt&) {},
            [&](const EnumDeclStmt& e) {
                if (!enums_.contains(e.name)) {
                    EnumInfo einfo;
                    einfo.variants = e.variants;
                    enums_[e.name] = std::move(einfo);
                }
            },
            [&](const VarDeclStmt& s) {
                Type init_type = check_expr(*s.initializer, diag);
                Type var_type = init_type;
                if (s.type) {
                    Type declared = resolve_type_expr(*s.type, diag);
                    if (!is_assignable(declared, init_type)) {
                        diag.error(
                            s.initializer->span,
                            std::format(
                                "cannot initialize `{}` of type `{}` with value of type `{}`",
                                s.name, declared.to_string(), init_type.to_string()
                            )
                        );
                    }
                    var_type = declared;
                } else if (init_type.is_void()) {
                    diag.error(s.initializer->span, std::format("cannot bind variable `{}` to `void`", s.name));
                    var_type = Type::make_error();
                } else if (init_type.kind == TypeKind::None) {
                    diag.error(
                        s.initializer->span,
                        std::format("cannot infer type for `{}` from `none`", s.name),
                        "add an explicit optional type annotation, e.g. `let x: int? = none`"
                    );
                    var_type = Type::make_error();
                }
                define_var(
                    s.name,
                    std::move(var_type),
                    s.is_mutable,
                    stmt.span,
                    /*track_unused=*/(in_function_ && scopes_.size() > 1)
                );
            },
            [&](const FuncDeclStmt& s) {
                register_func_decl(s, diag);
                check_func_body(s, nullptr, false, diag);
            },
            [&](const TypeDeclStmt& s) {
                register_type_decl(s, diag);
                populate_type_members(s, diag);
                check_type_bodies(s, diag);
            },
            [&](const ReturnStmt& s) {
                if (!in_function_) {
                    diag.error(stmt.span, "`return` can only be used inside a function");
                    return;
                }
                if (s.value) {
                    Type val_type = check_expr(*s.value, diag);
                    if (expected_return_type_.is_void()) {
                        diag.error(
                            s.value->span,
                            "cannot return a value from a `void` function",
                            "add `-> ReturnType` to the function signature"
                        );
                    } else if (!is_assignable(expected_return_type_, val_type)) {
                        diag.error(
                            s.value->span,
                            std::format(
                                "return type mismatch: expected `{}`, got `{}`",
                                expected_return_type_.to_string(), val_type.to_string()
                            )
                        );
                    }
                } else if (!expected_return_type_.is_void() && !expected_return_type_.is_error()) {
                    diag.error(
                        stmt.span,
                        std::format("expected a return value of type `{}`", expected_return_type_.to_string())
                    );
                }
            },
            [&](const WhileStmt& s) {
                Type cond = check_expr(*s.condition, diag);
                if (!cond.is_error() && cond.kind != TypeKind::Bool) {
                    diag.error(
                        s.condition->span,
                        std::format("`while` condition must be `bool`, got `{}`", cond.to_string())
                    );
                }
                ++loop_depth_;
                (void)check_block(s.body, diag);
                --loop_depth_;
            },
            [&](const LoopStmt& s) {
                ++loop_depth_;
                (void)check_block(s.body, diag);
                --loop_depth_;
            },
            [&](const ForStmt& s) {
                Type iter_t = check_expr(*s.iterable, diag);
                Type elem_t = Type::make_error();
                if (iter_t.kind == TypeKind::Range) {
                    elem_t = Type::make_int();
                } else if (iter_t.kind == TypeKind::List) {
                    elem_t = iter_t.element_type.empty()
                        ? Type::make_error()
                        : resolve_type_name(iter_t.element_type, s.iterable->span, &diag);
                } else if (!iter_t.is_error()) {
                    diag.error(
                        s.iterable->span,
                        std::format("`for` loop requires a range (`0..n`) or list, got `{}`", iter_t.to_string())
                    );
                }
                push_scope();
                define_var(s.var_name, elem_t, false);
                ++loop_depth_;
                (void)check_block(s.body, diag);
                --loop_depth_;
                pop_scope();
            },
            [&](const BreakStmt&) {
                if (loop_depth_ == 0) {
                    diag.error(stmt.span, "`break` can only be used inside a loop");
                }
            },
            [&](const ContinueStmt&) {
                if (loop_depth_ == 0) {
                    diag.error(stmt.span, "`continue` can only be used inside a loop");
                }
            },
            [&](const DeferStmt& s) {
                const bool saved_in_fn = in_function_;
                const int saved_loop = loop_depth_;
                in_function_ = false;
                loop_depth_ = 0;
                (void)check_block(s.body, diag);
                in_function_ = saved_in_fn;
                loop_depth_ = saved_loop;
            },
            [&](const ExprStmt& s) {
                (void)check_expr(*s.expr, diag);
            },
        },
        stmt.node
    );
}

Type TypeChecker::check_expr(const Expr& expr, DiagnosticEngine& diag, bool allow_failable_call) {
    return std::visit(
        Overloaded{
            [&](const IntLiteralExpr&) -> Type { return Type::make_int(); },
            [&](const FloatLiteralExpr&) -> Type { return Type::make_float(); },
            [&](const BoolLiteralExpr&) -> Type { return Type::make_bool(); },
            [&](const NoneLiteralExpr&) -> Type { return Type::make_none(); },
            [&](const StringLiteralExpr&) -> Type { return Type::make_string(); },
            [&](const InterpolatedStringExpr& e) -> Type {
                for (const auto& part : e.parts) {
                    (void)check_expr(*part, diag);
                }
                return Type::make_string();
            },
            [&](const ListLiteralExpr& e) -> Type {
                if (e.elements.empty()) {
                    return Type::make_list("");
                }
                Type elem_t = check_expr(*e.elements[0], diag);
                for (std::size_t i = 1; i < e.elements.size(); ++i) {
                    Type next_t = check_expr(*e.elements[i], diag);
                    if (elem_t.kind == TypeKind::Int && next_t.kind == TypeKind::Float) {
                        elem_t = Type::make_float();
                    } else if (!is_assignable(elem_t, next_t)) {
                        diag.error(
                            e.elements[i]->span,
                            std::format(
                                "list element has type `{}`, expected `{}`",
                                next_t.to_string(), elem_t.to_string()
                            )
                        );
                    }
                }
                return elem_t.is_error() ? Type::make_error() : Type::make_list(elem_t.to_string());
            },
            [&](const MapLiteralExpr& e) -> Type {
                if (e.entries.empty()) {
                    return Type::make_map("", "");
                }
                Type key_t = check_expr(*e.entries[0].first, diag);
                Type val_t = check_expr(*e.entries[0].second, diag);
                for (std::size_t i = 1; i < e.entries.size(); ++i) {
                    Type kt = check_expr(*e.entries[i].first, diag);
                    Type vt = check_expr(*e.entries[i].second, diag);
                    if (!is_assignable(key_t, kt)) {
                        diag.error(e.entries[i].first->span, std::format("map key has type `{}`, expected `{}`", kt.to_string(), key_t.to_string()));
                    }
                    if (val_t.kind == TypeKind::Int && vt.kind == TypeKind::Float) {
                        val_t = Type::make_float();
                    } else if (!is_assignable(val_t, vt)) {
                        diag.error(e.entries[i].second->span, std::format("map value has type `{}`, expected `{}`", vt.to_string(), val_t.to_string()));
                    }
                }
                if (key_t.is_error() || val_t.is_error()) return Type::make_error();
                return Type::make_map(key_t.to_string(), val_t.to_string());
            },
            [&](const RangeExpr& e) -> Type {
                Type s = check_expr(*e.start, diag);
                Type end = check_expr(*e.end, diag);
                if (!s.is_error() && s.kind != TypeKind::Int) {
                    diag.error(e.start->span, std::format("range start must be `int`, got `{}`", s.to_string()));
                }
                if (!end.is_error() && end.kind != TypeKind::Int) {
                    diag.error(e.end->span, std::format("range end must be `int`, got `{}`", end.to_string()));
                }
                return Type::make_range();
            },
            [&](const IndexExpr& e) -> Type {
                Type obj_t = check_expr(*e.object, diag);
                Type idx_t = check_expr(*e.index, diag);
                if (!idx_t.is_error() && idx_t.kind != TypeKind::Int) {
                    diag.error(e.index->span, std::format("list index must be `int`, got `{}`", idx_t.to_string()));
                }
                if (obj_t.is_error()) return Type::make_error();
                if (obj_t.kind != TypeKind::List) {
                    diag.error(e.object->span, std::format("cannot index into non-list type `{}`", obj_t.to_string()));
                    return Type::make_error();
                }
                if (obj_t.element_type.empty()) return Type::make_error();
                return resolve_type_name(obj_t.element_type, expr.span, &diag);
            },
            [&](const EnumVariantExpr& e) -> Type {
                auto it = enums_.find(e.enum_name);
                if (it == enums_.end()) {
                    diag.error(expr.span, std::format("unknown enum `{}`", e.enum_name));
                    return Type::make_error();
                }
                const auto& variants = it->second.variants;
                if (std::find(variants.begin(), variants.end(), e.variant_name) == variants.end()) {
                    diag.error(expr.span, std::format("enum `{}` has no variant `{}`", e.enum_name, e.variant_name));
                    return Type::make_error();
                }
                return Type::make_enum(e.enum_name);
            },
            [&](const IdentifierExpr& e) -> Type {
                if (auto* sym = lookup_var_mut(e.name)) {
                    sym->used = true;
                    return sym->type;
                }
                if (auto fit = functions_.find(e.name); fit != functions_.end()) {
                    return Type::make_func(fit->second.param_types, fit->second.return_type);
                }
                diag.error(expr.span, std::format("undefined variable `{}`", e.name));
                return Type::make_error();
            },
            [&](const SelfExpr&) -> Type {
                if (!current_self_type_) {
                    diag.error(expr.span, "`self` can only be used inside a struct, class, or component method");
                    return Type::make_error();
                }
                return *current_self_type_;
            },
            [&](const MemberExpr& e) -> Type {
                Type obj_type = check_expr(*e.object, diag);
                if (obj_type.is_error()) {
                    return Type::make_error();
                }
                if (!obj_type.is_user_type()) {
                    diag.error(
                        expr.span,
                        std::format("type `{}` has no member `{}`", obj_type.to_string(), e.member)
                    );
                    return Type::make_error();
                }
                const auto* tdef = lookup_type_def(obj_type.name);
                if (!tdef) {
                    return Type::make_error();
                }
                if (auto fit = tdef->field_indices.find(e.member); fit != tdef->field_indices.end()) {
                    return tdef->fields[fit->second].type;
                }
                diag.error(
                    expr.span,
                    std::format("type `{}` has no field `{}`", obj_type.name, e.member)
                );
                return Type::make_error();
            },
            [&](const SafeMemberExpr& e) -> Type {
                Type obj_type = check_expr(*e.object, diag);
                if (obj_type.is_error()) return Type::make_error();
                if (obj_type.kind == TypeKind::None) return Type::make_none();
                if (obj_type.kind != TypeKind::Optional) {
                    diag.error(
                        expr.span,
                        std::format("safe navigation `?.` requires an optional (`T?`) receiver, got `{}`", obj_type.to_string()),
                        std::format("use `.{}` directly on non-optional values", e.member)
                    );
                    return Type::make_error();
                }
                Type inner = resolve_type_name(obj_type.element_type, e.object->span, &diag);
                if (inner.is_error()) return Type::make_error();
                if (!inner.is_user_type()) {
                    diag.error(expr.span, std::format("type `{}` has no member `{}`", inner.to_string(), e.member));
                    return Type::make_error();
                }
                const auto* tdef = lookup_type_def(inner.name);
                if (!tdef) return Type::make_error();
                auto fit = tdef->field_indices.find(e.member);
                if (fit == tdef->field_indices.end()) {
                    diag.error(expr.span, std::format("type `{}` has no field `{}`", inner.name, e.member));
                    return Type::make_error();
                }
                const Type& ftype = tdef->fields[fit->second].type;
                return (ftype.kind == TypeKind::Optional) ? ftype : Type::make_optional(ftype.to_string());
            },
            [&](const CoalesceExpr& e) -> Type {
                const Type* recv_ptr = nullptr;
                Type recv_storage;
                if (const auto* call = std::get_if<CallExpr>(&e.left->node)) {
                    if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
                        recv_storage = check_expr(*mem->object, diag);
                        recv_ptr = &recv_storage;
                    }
                }
                const bool lhs_failable = is_failable_call_expr(*e.left, functions_, type_defs_, recv_ptr);
                Type lhs = check_expr(*e.left, diag, /*allow_failable_call=*/true);
                Type rhs = check_expr(*e.right, diag);
                if (lhs.is_error() || rhs.is_error()) return Type::make_error();

                if (lhs_failable) {
                    if (is_assignable(lhs, rhs)) return lhs;
                    if (is_assignable(rhs, lhs)) return rhs;
                    diag.error(
                        expr.span,
                        std::format("`??` fallback type `{}` is incompatible with `{}`", rhs.to_string(), lhs.to_string())
                    );
                    return Type::make_error();
                }
                if (lhs.kind == TypeKind::None) {
                    return rhs;
                }
                if (lhs.kind == TypeKind::Optional) {
                    Type inner = resolve_type_name(lhs.element_type, e.left->span, &diag);
                    if (rhs.kind == TypeKind::Optional || rhs.kind == TypeKind::None) {
                        if (is_assignable(lhs, rhs)) return lhs;
                    }
                    if (is_assignable(inner, rhs)) return inner;
                    if (is_assignable(rhs, inner)) return rhs;
                    diag.error(
                        expr.span,
                        std::format("`??` fallback type `{}` is incompatible with optional `{}`", rhs.to_string(), lhs.to_string())
                    );
                    return Type::make_error();
                }
                diag.error(
                    e.left->span,
                    std::format("left side of `??` must be an optional (`T?`) or a `<decides>` call, got `{}`", lhs.to_string())
                );
                return Type::make_error();
            },
            [&](const UnaryExpr& e) -> Type {
                Type op_type = check_expr(*e.operand, diag);
                if (op_type.is_error()) {
                    return Type::make_error();
                }
                if (e.op == TokenKind::Minus) {
                    if (op_type.is_number()) {
                        return op_type;
                    }
                    if (op_type.is_user_type()) {
                        if (const auto* tdef = lookup_type_def(op_type.name)) {
                            if (auto mit = tdef->methods.find("__op_neg"); mit != tdef->methods.end() && mit->second.param_types.empty()) {
                                return mit->second.return_type;
                            }
                        }
                    }
                    diag.error(expr.span, std::format("cannot negate value of type `{}`", op_type.to_string()));
                    return Type::make_error();
                }
                if (e.op == TokenKind::Bang) {
                    if (op_type.kind == TypeKind::Bool) {
                        return Type::make_bool();
                    }
                    diag.error(expr.span, std::format("logical `!` requires `bool`, got `{}`", op_type.to_string()));
                    return Type::make_error();
                }
                return Type::make_error();
            },
            [&](const TryExpr& e) -> Type {
                if (!in_decides_) {
                    diag.error(
                        expr.span,
                        "`?` can only be used inside a `<decides>` function",
                        "add `<decides>` to the enclosing function, or handle failure using `if let x = ... { ... }`"
                    );
                    (void)check_expr(*e.operand, diag, /*allow_failable_call=*/true);
                    return Type::make_error();
                }

                if (const auto* call = std::get_if<CallExpr>(&e.operand->node)) {
                    Type call_t = check_call(*call, e.operand->span, diag, /*allow_failable_call=*/true);
                    if (call_t.kind == TypeKind::Optional) {
                        return resolve_type_name(call_t.element_type, expr.span, &diag);
                    }
                    return call_t;
                }

                Type op_type = check_expr(*e.operand, diag, /*allow_failable_call=*/true);
                if (op_type.is_error()) {
                    return Type::make_error();
                }
                if (op_type.kind == TypeKind::Bool) {
                    return Type::make_bool();
                }
                if (op_type.kind == TypeKind::Optional) {
                    return resolve_type_name(op_type.element_type, expr.span, &diag);
                }
                diag.error(
                    expr.span,
                    std::format("`?` expects a `<decides>` call, optional (`T?`), or `bool` guard, got `{}`", op_type.to_string())
                );
                return Type::make_error();
            },
            [&](const BinaryExpr& e) -> Type {
                Type lhs = check_expr(*e.left, diag);
                Type rhs = check_expr(*e.right, diag);
                if (lhs.is_error() || rhs.is_error()) {
                    return Type::make_error();
                }

                if (e.op == TokenKind::AmpAmp || e.op == TokenKind::PipePipe) {
                    if (lhs.kind != TypeKind::Bool || rhs.kind != TypeKind::Bool) {
                        diag.error(
                            expr.span,
                            std::format(
                                "logical operator requires `bool` operands, got `{}` and `{}`",
                                lhs.to_string(), rhs.to_string()
                            )
                        );
                        return Type::make_error();
                    }
                    return Type::make_bool();
                }

                if (e.op == TokenKind::EqualEqual || e.op == TokenKind::BangEqual) {
                    if (lhs == rhs || (lhs.is_number() && rhs.is_number()) ||
                        is_assignable(lhs, rhs) || is_assignable(rhs, lhs)) {
                        return Type::make_bool();
                    }
                    diag.error(
                        expr.span,
                        std::format("cannot compare `{}` and `{}`", lhs.to_string(), rhs.to_string())
                    );
                    return Type::make_error();
                }

                if (e.op == TokenKind::Plus && lhs.kind == TypeKind::String && rhs.kind == TypeKind::String) {
                    return Type::make_string();
                }

                if (lhs.is_number() && rhs.is_number()) {
                    switch (e.op) {
                        case TokenKind::Plus:
                        case TokenKind::Minus:
                        case TokenKind::Star:
                        case TokenKind::Slash:
                        case TokenKind::Percent:
                            return (lhs.kind == TypeKind::Float || rhs.kind == TypeKind::Float)
                                ? Type::make_float()
                                : Type::make_int();
                        case TokenKind::Less:
                        case TokenKind::LessEqual:
                        case TokenKind::Greater:
                        case TokenKind::GreaterEqual:
                            return Type::make_bool();
                        default:
                            break;
                    }
                }

                if (lhs.is_user_type()) {
                    const char* op_method = nullptr;
                    switch (e.op) {
                        case TokenKind::Plus: op_method = "__op_add"; break;
                        case TokenKind::Minus: op_method = "__op_sub"; break;
                        case TokenKind::Star: op_method = "__op_mul"; break;
                        case TokenKind::Slash: op_method = "__op_div"; break;
                        default: break;
                    }
                    if (op_method) {
                        if (const auto* tdef = lookup_type_def(lhs.name)) {
                            if (auto mit = tdef->methods.find(op_method);
                                mit != tdef->methods.end() && mit->second.param_types.size() == 1) {
                                if (!is_assignable(mit->second.param_types[0], rhs)) {
                                    diag.error(
                                        e.right->span,
                                        std::format(
                                            "operator `{}` on `{}` expects `{}`, got `{}`",
                                            token_kind_name(e.op), lhs.name,
                                            mit->second.param_types[0].to_string(), rhs.to_string()
                                        )
                                    );
                                    return Type::make_error();
                                }
                                return mit->second.return_type;
                            }
                        }
                    }
                }

                std::string hint;
                if (e.op == TokenKind::Plus && (lhs.kind == TypeKind::String || rhs.kind == TypeKind::String)) {
                    hint = "use `str(...)` to convert values before concatenating with a string";
                }
                diag.error(
                    expr.span,
                    std::format(
                        "operator `{}` is not supported for `{}` and `{}`",
                        token_kind_name(e.op), lhs.to_string(), rhs.to_string()
                    ),
                    std::move(hint)
                );
                return Type::make_error();
            },
            [&](const AssignExpr& e) -> Type {
                Type rhs = check_expr(*e.value, diag);
                Type target_type = Type::make_error();

                if (const auto* ident = std::get_if<IdentifierExpr>(&e.target->node)) {
                    auto* sym = lookup_var_mut(ident->name);
                    if (!sym) {
                        diag.error(e.target->span, std::format("cannot assign to undefined variable `{}`", ident->name));
                        return Type::make_error();
                    }
                    sym->used = true;
                    sym->mutated = true;
                    if (!sym->is_mutable) {
                        diag.error(
                            expr.span,
                            std::format("cannot assign to immutable variable `{}`", ident->name),
                            std::format("declare `{}` with `var` instead of `let` if it needs to change", ident->name)
                        );
                    }
                    target_type = sym->type;
                } else if (const auto* mem = std::get_if<MemberExpr>(&e.target->node)) {
                    if (const auto* owner_id = std::get_if<IdentifierExpr>(&mem->object->node)) {
                        if (auto* osym = lookup_var_mut(owner_id->name)) {
                            osym->mutated = true;
                        }
                    }
                    Type obj_type = check_expr(*mem->object, diag);
                    if (obj_type.is_error()) {
                        return Type::make_error();
                    }
                    const auto* tdef = lookup_type_def(obj_type.name);
                    if (!tdef) {
                        diag.error(e.target->span, std::format("type `{}` has no fields", obj_type.to_string()));
                        return Type::make_error();
                    }
                    auto fit = tdef->field_indices.find(mem->member);
                    if (fit == tdef->field_indices.end()) {
                        diag.error(e.target->span, std::format("type `{}` has no field `{}`", obj_type.name, mem->member));
                        return Type::make_error();
                    }
                    const FieldInfo& field = tdef->fields[fit->second];
                    if (!field.is_mutable) {
                        diag.error(
                            expr.span,
                            std::format("cannot assign to immutable field `{}.{}`", obj_type.name, field.name),
                            "declare this field with `var` if it needs to be modified"
                        );
                    }
                    if (obj_type.kind == TypeKind::Struct) {
                        if (const auto* owner_ident = std::get_if<IdentifierExpr>(&mem->object->node)) {
                            if (const auto* sym = lookup_var(owner_ident->name); sym && !sym->is_mutable) {
                                diag.error(
                                    expr.span,
                                    std::format("cannot mutate field `{}` of immutable struct `{}`", field.name, owner_ident->name),
                                    std::format("declare `{}` with `var` instead of `let`", owner_ident->name)
                                );
                            }
                        } else if (std::holds_alternative<SelfExpr>(mem->object->node) && !current_self_mutable_) {
                            diag.error(
                                expr.span,
                                std::format("cannot mutate field `{}` on immutable value-type `self`", field.name),
                                "return a new struct value from struct methods, or use a `class` for mutable reference objects"
                            );
                        }
                    }
                    target_type = field.type;
                } else if (const auto* idx = std::get_if<IndexExpr>(&e.target->node)) {
                    if (const auto* owner_id = std::get_if<IdentifierExpr>(&idx->object->node)) {
                        if (auto* osym = lookup_var_mut(owner_id->name)) {
                            osym->mutated = true;
                        }
                    }
                    Type obj_t = check_expr(*idx->object, diag);
                    Type idx_t = check_expr(*idx->index, diag);
                    if (obj_t.kind == TypeKind::List) {
                        if (!idx_t.is_error() && idx_t.kind != TypeKind::Int) {
                            diag.error(idx->index->span, std::format("list index must be `int`, got `{}`", idx_t.to_string()));
                        }
                        if (!obj_t.element_type.empty()) {
                            target_type = resolve_type_name(obj_t.element_type, idx->object->span, &diag);
                        }
                    } else if (obj_t.kind == TypeKind::Map) {
                        Type kt = obj_t.key_type.empty() ? Type::make_error() : resolve_type_name(obj_t.key_type, idx->object->span, &diag);
                        if (!kt.is_error() && !is_assignable(kt, idx_t)) {
                            diag.error(idx->index->span, std::format("map key expects `{}`, got `{}`", kt.to_string(), idx_t.to_string()));
                        }
                        if (!obj_t.element_type.empty()) {
                            target_type = resolve_type_name(obj_t.element_type, idx->object->span, &diag);
                        }
                    } else if (!obj_t.is_error()) {
                        diag.error(idx->object->span, std::format("cannot index-assign type `{}`", obj_t.to_string()));
                        return Type::make_error();
                    }
                }

                if (e.op == TokenKind::Equal) {
                    if (!is_assignable(target_type, rhs)) {
                        diag.error(
                            e.value->span,
                            std::format("cannot assign `{}` to `{}`", rhs.to_string(), target_type.to_string())
                        );
                    }
                    return target_type;
                }

                if (e.op == TokenKind::PlusEqual && target_type.kind == TypeKind::String && rhs.kind == TypeKind::String) {
                    return target_type;
                }
                if (target_type.is_number() && rhs.is_number()) {
                    if (target_type.kind == TypeKind::Int && rhs.kind == TypeKind::Float) {
                        diag.error(
                            e.value->span,
                            "cannot narrow `float` into `int` in compound assignment",
                            "use `int(...)` explicitly or change the target variable to `float`"
                        );
                    }
                    return target_type;
                }

                if (target_type.is_user_type()) {
                    const char* op_method = nullptr;
                    switch (e.op) {
                        case TokenKind::PlusEqual: op_method = "__op_add"; break;
                        case TokenKind::MinusEqual: op_method = "__op_sub"; break;
                        case TokenKind::StarEqual: op_method = "__op_mul"; break;
                        case TokenKind::SlashEqual: op_method = "__op_div"; break;
                        default: break;
                    }
                    if (op_method) {
                        if (const auto* tdef = lookup_type_def(target_type.name)) {
                            if (auto mit = tdef->methods.find(op_method);
                                mit != tdef->methods.end() && mit->second.param_types.size() == 1) {
                                if (!is_assignable(mit->second.param_types[0], rhs)) {
                                    diag.error(
                                        e.value->span,
                                        std::format(
                                            "compound operator on `{}` expects `{}`, got `{}`",
                                            target_type.name, mit->second.param_types[0].to_string(), rhs.to_string()
                                        )
                                    );
                                } else if (!is_assignable(target_type, mit->second.return_type)) {
                                    diag.error(
                                        expr.span,
                                        std::format(
                                            "operator result `{}` cannot be assigned back to `{}`",
                                            mit->second.return_type.to_string(), target_type.to_string()
                                        )
                                    );
                                }
                                return target_type;
                            }
                        }
                    }
                }

                if (!target_type.is_error() && !rhs.is_error()) {
                    diag.error(
                        expr.span,
                        std::format("invalid compound assignment between `{}` and `{}`", target_type.to_string(), rhs.to_string())
                    );
                }
                return target_type;
            },
            [&](const CallExpr& e) -> Type {
                return check_call(e, expr.span, diag, allow_failable_call);
            },
            [&](const BlockExpr& e) -> Type {
                return check_block(e, diag);
            },
            [&](const IfExpr& e) -> Type {
                Type cond = check_expr(*e.condition, diag);
                if (!cond.is_error() && cond.kind != TypeKind::Bool) {
                    diag.error(
                        e.condition->span,
                        std::format("`if` condition must be `bool`, got `{}`", cond.to_string())
                    );
                }
                Type then_type = check_block(e.then_branch, diag);
                if (!e.else_branch) {
                    return Type::make_void();
                }
                Type else_type = check_expr(**e.else_branch, diag);
                if (then_type.is_error() || else_type.is_error()) {
                    return Type::make_error();
                }
                if (then_type == else_type) {
                    return then_type;
                }
                if (then_type.is_number() && else_type.is_number()) {
                    return Type::make_float();
                }
                if (is_assignable(then_type, else_type)) {
                    return then_type;
                }
                if (is_assignable(else_type, then_type)) {
                    return else_type;
                }
                if (then_type.kind == TypeKind::None) {
                    return Type::make_optional(else_type.to_string());
                }
                if (else_type.kind == TypeKind::None) {
                    return Type::make_optional(then_type.to_string());
                }
                if (then_type.is_void() || else_type.is_void()) {
                    return Type::make_void();
                }
                diag.error(
                    expr.span,
                    std::format(
                        "`if` and `else` branches return incompatible types `{}` and `{}`",
                        then_type.to_string(), else_type.to_string()
                    )
                );
                return Type::make_error();
            },
            [&](const IfLetExpr& e) -> Type {
                const Type* recv_ptr = nullptr;
                Type recv_storage;
                if (const auto* call = std::get_if<CallExpr>(&e.failable_expr->node)) {
                    if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
                        recv_storage = check_expr(*mem->object, diag);
                        recv_ptr = &recv_storage;
                    }
                }

                Type raw_type = check_expr(*e.failable_expr, diag, /*allow_failable_call=*/true);
                Type bound_type = raw_type;
                if (!raw_type.is_error()) {
                    const bool is_failable = is_failable_call_expr(*e.failable_expr, functions_, type_defs_, recv_ptr);
                    if (raw_type.kind == TypeKind::Optional) {
                        bound_type = resolve_type_name(raw_type.element_type, e.failable_expr->span, &diag);
                    } else if (!is_failable) {
                        diag.error(
                            e.failable_expr->span,
                            "`if let` expects a `<decides>` call or an optional (`T?`) expression",
                            "mark the called function with `<decides>` or pass an optional value"
                        );
                    } else if (bound_type.is_void()) {
                        diag.error(
                            e.failable_expr->span,
                            "cannot bind `void` result in `if let`"
                        );
                    }
                }

                push_scope();
                define_var(e.binding_name, bound_type, false);
                Type then_type = check_block(e.then_branch, diag);
                pop_scope();

                if (!e.else_branch) {
                    return Type::make_void();
                }
                Type else_type = check_expr(**e.else_branch, diag);
                if (then_type.is_error() || else_type.is_error()) {
                    return Type::make_error();
                }
                if (then_type == else_type) {
                    return then_type;
                }
                if (then_type.is_number() && else_type.is_number()) {
                    return Type::make_float();
                }
                if (is_assignable(then_type, else_type)) {
                    return then_type;
                }
                if (is_assignable(else_type, then_type)) {
                    return else_type;
                }
                if (then_type.kind == TypeKind::None) {
                    return Type::make_optional(else_type.to_string());
                }
                if (else_type.kind == TypeKind::None) {
                    return Type::make_optional(then_type.to_string());
                }
                if (then_type.is_void() || else_type.is_void()) {
                    return Type::make_void();
                }
                diag.error(
                    expr.span,
                    std::format(
                        "`if let` and `else` branches return incompatible types `{}` and `{}`",
                        then_type.to_string(), else_type.to_string()
                    )
                );
                return Type::make_error();
            },
            [&](const MatchExpr& e) -> Type {
                Type subj_t = check_expr(*e.subject, diag);
                if (e.arms.empty()) {
                    diag.error(expr.span, "`match` expression must have at least one arm");
                    return Type::make_error();
                }

                bool has_wildcard = false;
                std::vector<std::string> covered_variants;
                std::optional<Type> result_type;

                for (const auto& arm : e.arms) {
                    push_scope();
                    if (!arm.pattern) {
                        has_wildcard = true;
                    } else {
                        Type pat_t = check_expr(**arm.pattern, diag);
                        if (!subj_t.is_error() && !pat_t.is_error() && pat_t != subj_t &&
                            !(subj_t.is_number() && pat_t.is_number())) {
                            diag.error(
                                (*arm.pattern)->span,
                                std::format(
                                    "`match` arm pattern has type `{}`, expected `{}`",
                                    pat_t.to_string(), subj_t.to_string()
                                )
                            );
                        }
                        if (const auto* ev = std::get_if<EnumVariantExpr>(&(*arm.pattern)->node)) {
                            if (ev->enum_name == subj_t.name) {
                                covered_variants.push_back(ev->variant_name);
                                if (auto eit = enums_.find(ev->enum_name); eit != enums_.end()) {
                                    auto pit = eit->second.payloads.find(ev->variant_name);
                                    const std::size_t expected_n = (pit != eit->second.payloads.end()) ? pit->second.size() : 0;
                                    if (!arm.bindings.empty()) {
                                        if (arm.bindings.size() != expected_n) {
                                            diag.error(
                                                arm.span,
                                                std::format(
                                                    "pattern `{}::{}` expects {} payload binding(s), got {}",
                                                    ev->enum_name, ev->variant_name, expected_n, arm.bindings.size()
                                                )
                                            );
                                        } else {
                                            for (std::size_t bi = 0; bi < arm.bindings.size(); ++bi) {
                                                if (arm.bindings[bi] != "_") {
                                                    define_var(arm.bindings[bi], pit->second[bi], false);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    Type body_t = check_expr(*arm.body, diag);
                    pop_scope();
                    if (!result_type) {
                        result_type = body_t;
                    } else if (!body_t.is_error() && !result_type->is_error() && body_t != *result_type) {
                        if (result_type->is_number() && body_t.is_number()) {
                            result_type = Type::make_float();
                        } else if (result_type->is_void() || body_t.is_void()) {
                            result_type = Type::make_void();
                        } else {
                            diag.error(
                                arm.body->span,
                                std::format(
                                    "`match` arm returns `{}`, expected `{}`",
                                    body_t.to_string(), result_type->to_string()
                                )
                            );
                        }
                    }
                }

                // Exhaustiveness check for enum match expressions!
                if (subj_t.kind == TypeKind::Enum && !has_wildcard) {
                    if (auto eit = enums_.find(subj_t.name); eit != enums_.end()) {
                        for (const auto& v : eit->second.variants) {
                            if (std::find(covered_variants.begin(), covered_variants.end(), v) == covered_variants.end()) {
                                diag.error(
                                    expr.span,
                                    std::format("non-exhaustive `match` on enum `{}`: missing variant `{}::{}`", subj_t.name, subj_t.name, v),
                                    "handle every variant or add a wildcard `_ => ...` arm"
                                );
                                break;
                            }
                        }
                    }
                }

                return result_type.value_or(Type::make_void());
            },
            [&](const AwaitExpr& e) -> Type {
                if (!in_suspends_) {
                    diag.error(
                        expr.span,
                        "`await` can only be used inside a `<suspends>` function",
                        "add `<suspends>` to the enclosing function"
                    );
                }
                const auto* mem = std::get_if<MemberExpr>(&e.signal_expr->node);
                if (!mem) {
                    diag.error(e.signal_expr->span, "`await` expects a signal reference like `obj.on_event`");
                    return Type::make_error();
                }
                Type obj_type = check_expr(*mem->object, diag);
                if (obj_type.is_error()) {
                    return Type::make_error();
                }
                const auto* tdef = lookup_type_def(obj_type.name);
                if (!tdef) {
                    diag.error(e.signal_expr->span, std::format("type `{}` has no signal `{}`", obj_type.to_string(), mem->member));
                    return Type::make_error();
                }
                auto sit = tdef->signals.find(mem->member);
                if (sit == tdef->signals.end()) {
                    diag.error(e.signal_expr->span, std::format("type `{}` has no signal `{}`", obj_type.name, mem->member));
                    return Type::make_error();
                }
                if (sit->second.param_types.empty()) {
                    return Type::make_void();
                }
                return sit->second.param_types[0];
            },
            [&](const SpawnExpr& e) -> Type {
                if (e.is_branch && !in_suspends_) {
                    diag.error(
                        expr.span,
                        "`branch` can only be used inside a `<suspends>` function",
                        "add `<suspends>` to the enclosing function, or use detached `spawn`"
                    );
                }
                const bool prev_suspends = in_suspends_;
                in_suspends_ = true;
                (void)check_expr(*e.body, diag);
                in_suspends_ = prev_suspends;
                return Type::make_void();
            },
            [&](const ConcurrencyExpr& e) -> Type {
                if (!in_suspends_) {
                    const char* kw = (e.kind == ConcurrencyKind::Race) ? "race"
                        : (e.kind == ConcurrencyKind::Sync ? "sync" : "rush");
                    diag.error(
                        expr.span,
                        std::format("`{}` can only be used inside a `<suspends>` function", kw),
                        "add `<suspends>` to the enclosing function"
                    );
                }
                for (const auto& branch : e.branches) {
                    push_scope();
                    check_stmt(*branch, diag);
                    pop_scope();
                }
                return Type::make_void();
            },
            [&](const LambdaExpr& e) -> Type {
                std::vector<Type> ptypes;
                ptypes.reserve(e.params.size());
                push_scope();
                for (const auto& p : e.params) {
                    Type pt = p.type ? resolve_type_expr(*p.type, diag) : Type::make_error();
                    if (!p.type) {
                        diag.error(p.span, std::format("lambda parameter `{}` requires a type annotation", p.name));
                    }
                    ptypes.push_back(pt);
                    define_var(p.name, pt, false);
                }
                Type expected_ret = e.return_type ? resolve_type_expr(*e.return_type, diag) : Type::make_error();
                const bool prev_in_fn = in_function_;
                const Type prev_ret = expected_return_type_;
                in_function_ = true;
                expected_return_type_ = e.return_type ? expected_ret : Type::make_void();
                Type body_t = check_expr(*e.body, diag);
                in_function_ = prev_in_fn;
                expected_return_type_ = prev_ret;
                pop_scope();

                Type ret_t = e.return_type ? expected_ret : body_t;
                if (e.return_type && !expected_ret.is_void() && !is_assignable(expected_ret, body_t)) {
                    diag.error(
                        e.body->span,
                        std::format("lambda body returns `{}`, expected `{}`", body_t.to_string(), expected_ret.to_string())
                    );
                }
                return Type::make_func(std::move(ptypes), std::move(ret_t));
            },
        },
        expr.node
    );
}

Type TypeChecker::check_call(
    const CallExpr& call,
    SourceSpan span,
    DiagnosticEngine& diag,
    bool allow_failable_call
) {
    // Signal emission: `obj.signal_name.emit(args...)`
    if (const auto* outer_mem = std::get_if<MemberExpr>(&call.callee->node)) {
        if (outer_mem->member == "emit") {
            if (const auto* sig_mem = std::get_if<MemberExpr>(&outer_mem->object->node)) {
                Type obj_type = check_expr(*sig_mem->object, diag);
                if (obj_type.is_error()) {
                    return Type::make_error();
                }
                const auto* tdef = lookup_type_def(obj_type.name);
                if (tdef) {
                    if (auto sit = tdef->signals.find(sig_mem->member); sit != tdef->signals.end()) {
                        const SignalInfo& sinfo = sit->second;
                        if (call.args.size() != sinfo.param_types.size()) {
                            diag.error(
                                span,
                                std::format(
                                    "signal `{}.{}` expects {} argument(s), got {}",
                                    obj_type.name, sinfo.name, sinfo.param_types.size(), call.args.size()
                                )
                            );
                            return Type::make_void();
                        }
                        for (std::size_t i = 0; i < call.args.size(); ++i) {
                            Type arg_t = check_expr(*call.args[i], diag);
                            if (!is_assignable(sinfo.param_types[i], arg_t)) {
                                diag.error(
                                    call.args[i]->span,
                                    std::format(
                                        "argument {} of signal `{}.{}` expects `{}`, got `{}`",
                                        i + 1, obj_type.name, sinfo.name, sinfo.param_types[i].to_string(), arg_t.to_string()
                                    )
                                );
                            }
                        }
                        return Type::make_void();
                    }
                }
            }
        }

        if (outer_mem->member == "connect") {
            if (const auto* sig_mem = std::get_if<MemberExpr>(&outer_mem->object->node)) {
                Type obj_type = check_expr(*sig_mem->object, diag);
                if (obj_type.is_error()) {
                    return Type::make_error();
                }
                const auto* tdef = lookup_type_def(obj_type.name);
                if (tdef) {
                    if (auto sit = tdef->signals.find(sig_mem->member); sit != tdef->signals.end()) {
                        const SignalInfo& sinfo = sit->second;
                        if (call.args.size() != 1) {
                            diag.error(span, std::format("`{}.{}.connect` expects 1 callback function, got {}", obj_type.name, sinfo.name, call.args.size()));
                            return Type::make_void();
                        }
                        Type cb_t = check_expr(*call.args[0], diag);
                        Type expected_cb = Type::make_func(sinfo.param_types, Type::make_void());
                        if (!cb_t.is_error() && !is_assignable(expected_cb, cb_t)) {
                            diag.error(
                                call.args[0]->span,
                                std::format(
                                    "signal `{}.{}.connect` expects callback `{}`, got `{}`",
                                    obj_type.name, sinfo.name, expected_cb.to_string(), cb_t.to_string()
                                )
                            );
                        }
                        return Type::make_void();
                    }
                }
            }
        }

        // Standard method call: `obj.method(args...)`
        if (const auto* recv_id = std::get_if<IdentifierExpr>(&outer_mem->object->node)) {
            if (auto* rsym = lookup_var_mut(recv_id->name)) {
                if (outer_mem->member == "push" || outer_mem->member == "pop" ||
                    outer_mem->member == "remove_at" || outer_mem->member == "clear" ||
                    outer_mem->member == "set" || outer_mem->member == "remove" ||
                    rsym->type.kind == TypeKind::Class) {
                    rsym->mutated = true;
                }
            }
        }
        Type receiver = check_expr(*outer_mem->object, diag);
        if (receiver.is_error()) {
            return Type::make_error();
        }
        return check_method_call(receiver, outer_mem->member, call.args, span, diag, allow_failable_call);
    }

    // Tagged-union enum variant construction: `Damage::Crit(80.0, "Headshot")`
    if (const auto* ev = std::get_if<EnumVariantExpr>(&call.callee->node)) {
        auto eit = enums_.find(ev->enum_name);
        if (eit == enums_.end()) {
            diag.error(call.callee->span, std::format("unknown enum `{}`", ev->enum_name));
            return Type::make_error();
        }
        const auto& variants = eit->second.variants;
        if (std::find(variants.begin(), variants.end(), ev->variant_name) == variants.end()) {
            diag.error(call.callee->span, std::format("enum `{}` has no variant `{}`", ev->enum_name, ev->variant_name));
            return Type::make_error();
        }
        auto pit = eit->second.payloads.find(ev->variant_name);
        const std::size_t expected_n = (pit != eit->second.payloads.end()) ? pit->second.size() : 0;
        if (call.args.size() != expected_n) {
            diag.error(span, std::format("enum variant `{}::{}` expects {} payload argument(s), got {}", ev->enum_name, ev->variant_name, expected_n, call.args.size()));
            return Type::make_enum(ev->enum_name);
        }
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            Type at = check_expr(*call.args[i], diag);
            if (!is_assignable(pit->second[i], at)) {
                diag.error(call.args[i]->span, std::format("payload argument {} of `{}::{}` expects `{}`, got `{}`", i + 1, ev->enum_name, ev->variant_name, pit->second[i].to_string(), at.to_string()));
            }
        }
        return Type::make_enum(ev->enum_name);
    }

    const auto* ident = std::get_if<IdentifierExpr>(&call.callee->node);
    if (!ident) {
        // Calling a first-class function / closure expression: `((x: int) => x + 1)(5)` or `callbacks[0](...)`
        Type callee_t = check_expr(*call.callee, diag);
        if (callee_t.is_error()) return Type::make_error();
        if (callee_t.kind != TypeKind::Func) {
            diag.error(call.callee->span, std::format("cannot call non-function value of type `{}`", callee_t.to_string()));
            return Type::make_error();
        }
        if (call.args.size() != callee_t.func_params.size()) {
            diag.error(span, std::format("callback expects {} argument(s), got {}", callee_t.func_params.size(), call.args.size()));
        } else {
            for (std::size_t i = 0; i < call.args.size(); ++i) {
                Type at = check_expr(*call.args[i], diag);
                if (!is_assignable(callee_t.func_params[i], at)) {
                    diag.error(call.args[i]->span, std::format("argument {} expects `{}`, got `{}`", i + 1, callee_t.func_params[i].to_string(), at.to_string()));
                }
            }
        }
        return callee_t.func_return ? *callee_t.func_return : Type::make_void();
    }

    const std::string& name = ident->name;

    // Local/global variable holding a first-class function / closure: `cb(arg)`
    if (const auto* sym = lookup_var(name); sym && sym->type.kind == TypeKind::Func) {
        const Type& fn_t = sym->type;
        if (call.args.size() != fn_t.func_params.size()) {
            diag.error(span, std::format("function variable `{}` expects {} argument(s), got {}", name, fn_t.func_params.size(), call.args.size()));
        } else {
            for (std::size_t i = 0; i < call.args.size(); ++i) {
                Type at = check_expr(*call.args[i], diag);
                if (!is_assignable(fn_t.func_params[i], at)) {
                    diag.error(call.args[i]->span, std::format("argument {} of `{}` expects `{}`, got `{}`", i + 1, name, fn_t.func_params[i].to_string(), at.to_string()));
                }
            }
        }
        return fn_t.func_return ? *fn_t.func_return : Type::make_void();
    }

    // Built-in `<suspends>` timer: `sleep(seconds: float)`
    if (name == "sleep") {
        if (!in_suspends_) {
            diag.error(
                span,
                "`sleep` has `<suspends>` effect and can only be called inside a `<suspends>` function",
                "add `<suspends>` to the enclosing function"
            );
        }
        if (call.args.size() != 1) {
            diag.error(span, std::format("`sleep` expects 1 numeric argument (seconds), got {}", call.args.size()));
            return Type::make_void();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number()) {
            diag.error(call.args[0]->span, std::format("`sleep` expects `float` seconds, got `{}`", t.to_string()));
        }
        return Type::make_void();
    }

    // Standard built-in functions
    if (name == "print") {
        for (const auto& arg : call.args) {
            (void)check_expr(*arg, diag);
        }
        return Type::make_void();
    }
    if (name == "str") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`str` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        (void)check_expr(*call.args[0], diag);
        return Type::make_string();
    }
    if (name == "to_json") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`to_json` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        (void)check_expr(*call.args[0], diag);
        return Type::make_string();
    }
    if (name == "from_json") {
        if (!allow_failable_call) {
            diag.error(
                span,
                "`from_json<T>` has `<decides>` effect and may fail on invalid JSON",
                "use `from_json<T>(text)?` inside `<decides>`, `if let obj = from_json<T>(text) { ... }`, or `from_json<T>(text) ?? fallback`"
            );
        }
        if (call.type_args.size() != 1) {
            diag.error(span, "`from_json<T>` expects 1 target type argument (e.g. `from_json<SaveData>(text)`)");
            return Type::make_error();
        }
        if (call.args.size() != 1) {
            diag.error(span, std::format("`from_json` expects 1 `string` argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type arg_t = check_expr(*call.args[0], diag);
        if (!arg_t.is_error() && arg_t.kind != TypeKind::String) {
            diag.error(call.args[0]->span, std::format("`from_json` expects `string`, got `{}`", arg_t.to_string()));
        }
        return resolve_type_expr(call.type_args[0], diag);
    }
    if (name == "seed_rand") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`seed_rand` expects 1 `int` seed argument, got {}", call.args.size()));
            return Type::make_void();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && t.kind != TypeKind::Int) {
            diag.error(call.args[0]->span, std::format("`seed_rand` expects `int`, got `{}`", t.to_string()));
        }
        return Type::make_void();
    }
    if (name == "Weak" || name == "weak") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`{}` expects 1 class instance argument, got {}", name, call.args.size()));
            return Type::make_error();
        }
        Type arg_t = check_expr(*call.args[0], diag);
        if (arg_t.is_error()) return Type::make_error();
        if (arg_t.kind != TypeKind::Class) {
            diag.error(call.args[0]->span, std::format("`Weak` requires a `class` or `component` instance, got `{}`", arg_t.to_string()));
            return Type::make_error();
        }
        if (name == "Weak" && !call.type_args.empty()) {
            Type expected_t = resolve_type_expr(call.type_args[0], diag);
            if (!expected_t.is_error() && !is_assignable(expected_t, arg_t)) {
                diag.error(call.args[0]->span, std::format("`Weak<{}>` expects `{}`, got `{}`", expected_t.to_string(), expected_t.to_string(), arg_t.to_string()));
            }
            return expected_t.is_error() ? Type::make_weak(arg_t.name) : Type::make_weak(expected_t.name);
        }
        return Type::make_weak(arg_t.name);
    }
    if (name == "int") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`int` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number() && t.kind != TypeKind::Bool) {
            diag.error(call.args[0]->span, std::format("cannot convert `{}` to `int`", t.to_string()));
        }
        return Type::make_int();
    }
    if (name == "float") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`float` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number()) {
            diag.error(call.args[0]->span, std::format("cannot convert `{}` to `float`", t.to_string()));
        }
        return Type::make_float();
    }
    if (name == "len") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`len` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && t.kind != TypeKind::String && t.kind != TypeKind::List && t.kind != TypeKind::Map) {
            diag.error(call.args[0]->span, std::format("`len` expects `string`, list, or map, got `{}`", t.to_string()));
        }
        return Type::make_int();
    }
    if (name == "sqrt" || name == "sin" || name == "cos" || name == "tan" ||
        name == "asin" || name == "acos" || name == "deg_to_rad" || name == "rad_to_deg" ||
        name == "floor" || name == "ceil" || name == "round") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`{}` expects 1 numeric argument, got {}", name, call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number()) {
            diag.error(call.args[0]->span, std::format("`{}` expects a number, got `{}`", name, t.to_string()));
            return Type::make_error();
        }
        return Type::make_float();
    }
    if (name == "sign") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`sign` expects 1 numeric argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number()) {
            diag.error(call.args[0]->span, std::format("`sign` expects a number, got `{}`", t.to_string()));
            return Type::make_error();
        }
        return t;
    }
    if (name == "pow" || name == "atan2") {
        if (call.args.size() != 2) {
            diag.error(span, std::format("`{}` expects 2 numeric arguments, got {}", name, call.args.size()));
            return Type::make_error();
        }
        Type a = check_expr(*call.args[0], diag);
        Type b = check_expr(*call.args[1], diag);
        if (!a.is_error() && !a.is_number()) diag.error(call.args[0]->span, std::format("`{}` expects numeric arguments", name));
        if (!b.is_error() && !b.is_number()) diag.error(call.args[1]->span, std::format("`{}` expects numeric arguments", name));
        return Type::make_float();
    }
    if (name == "clamp") {
        if (call.args.size() != 3) {
            diag.error(span, std::format("`clamp` expects 3 numeric arguments, got {}", call.args.size()));
            return Type::make_error();
        }
        Type a = check_expr(*call.args[0], diag);
        Type lo = check_expr(*call.args[1], diag);
        Type hi = check_expr(*call.args[2], diag);
        if (!a.is_error() && !a.is_number()) diag.error(call.args[0]->span, "`clamp` expects numeric arguments");
        if (!lo.is_error() && !lo.is_number()) diag.error(call.args[1]->span, "`clamp` expects numeric arguments");
        if (!hi.is_error() && !hi.is_number()) diag.error(call.args[2]->span, "`clamp` expects numeric arguments");
        return (a.kind == TypeKind::Float || lo.kind == TypeKind::Float || hi.kind == TypeKind::Float)
            ? Type::make_float() : Type::make_int();
    }
    if (name == "lerp" || name == "move_toward" || name == "smoothstep") {
        if (call.args.size() != 3) {
            diag.error(span, std::format("`{}` expects 3 numeric arguments, got {}", name, call.args.size()));
            return Type::make_error();
        }
        for (const auto& arg : call.args) {
            Type t = check_expr(*arg, diag);
            if (!t.is_error() && !t.is_number()) diag.error(arg->span, std::format("`{}` expects numeric arguments", name));
        }
        return Type::make_float();
    }
    if (name == "clock_ms" || name == "rand_float") {
        if (!call.args.empty()) {
            diag.error(span, std::format("`{}` expects 0 arguments, got {}", name, call.args.size()));
            return Type::make_error();
        }
        return Type::make_float();
    }
    if (name == "rand_int") {
        if (call.args.size() != 2) {
            diag.error(span, std::format("`rand_int` expects 2 `int` arguments (lo, hi), got {}", call.args.size()));
            return Type::make_error();
        }
        Type lo = check_expr(*call.args[0], diag);
        Type hi = check_expr(*call.args[1], diag);
        if (!lo.is_error() && lo.kind != TypeKind::Int) diag.error(call.args[0]->span, "`rand_int` expects `int` bounds");
        if (!hi.is_error() && hi.kind != TypeKind::Int) diag.error(call.args[1]->span, "`rand_int` expects `int` bounds");
        return Type::make_int();
    }
    if (name == "abs") {
        if (call.args.size() != 1) {
            diag.error(span, std::format("`abs` expects 1 argument, got {}", call.args.size()));
            return Type::make_error();
        }
        Type t = check_expr(*call.args[0], diag);
        if (!t.is_error() && !t.is_number()) {
            diag.error(call.args[0]->span, std::format("`abs` expects a number, got `{}`", t.to_string()));
            return Type::make_error();
        }
        return t;
    }
    if (name == "min" || name == "max") {
        if (call.args.size() != 2) {
            diag.error(span, std::format("`{}` expects 2 arguments, got {}", name, call.args.size()));
            return Type::make_error();
        }
        Type a = check_expr(*call.args[0], diag);
        Type b = check_expr(*call.args[1], diag);
        if (a.is_error() || b.is_error()) return Type::make_error();
        if (!a.is_number() || !b.is_number()) {
            diag.error(span, std::format("`{}` expects numeric arguments", name));
            return Type::make_error();
        }
        return (a.kind == TypeKind::Float || b.kind == TypeKind::Float)
            ? Type::make_float()
            : Type::make_int();
    }

    // Type constructor call
    if (const auto* tdef = lookup_type_def(name)) {
        std::size_t required_count = 0;
        for (std::size_t i = 0; i < tdef->fields.size(); ++i) {
            if (!tdef->fields[i].has_default) {
                required_count = i + 1;
            }
        }
        if (call.args.size() < required_count || call.args.size() > tdef->fields.size()) {
            diag.error(
                span,
                std::format(
                    "`{}` constructor expects {} to {} argument(s), got {}",
                    name, required_count, tdef->fields.size(), call.args.size()
                )
            );
            return tdef->kind == TypeKind::Struct ? Type::make_struct(name) : Type::make_class(name);
        }
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            Type arg_type = check_expr(*call.args[i], diag);
            const FieldInfo& field = tdef->fields[i];
            if (!is_assignable(field.type, arg_type)) {
                diag.error(
                    call.args[i]->span,
                    std::format(
                        "argument {} for field `{}.{}` expects `{}`, got `{}`",
                        i + 1, name, field.name, field.type.to_string(), arg_type.to_string()
                    )
                );
            }
        }
        return tdef->kind == TypeKind::Struct ? Type::make_struct(name) : Type::make_class(name);
    }

    // User-defined or host-registered function call
    auto it = functions_.find(name);
    if (it == functions_.end()) {
        diag.error(call.callee->span, std::format("undefined function or type `{}`", name));
        return Type::make_error();
    }

    const FunctionSig& sig = it->second;
    if (sig.decides && !allow_failable_call) {
        diag.error(
            span,
            std::format("function `{}` has `<decides>` effect and may fail", name),
            std::format("call `{}(...)?` inside a `<decides>` function, or handle it with `if let x = {}(...) {{ ... }}`", name, name)
        );
    }
    if (sig.suspends && !in_suspends_) {
        diag.error(
            span,
            std::format("function `{}` has `<suspends>` effect and can only be called inside a `<suspends>` function", name),
            std::format("add `<suspends>` to the enclosing function, or launch it with `spawn {}(...)`", name)
        );
    }

    if (call.args.size() < sig.required_params || call.args.size() > sig.param_types.size()) {
        if (sig.required_params == sig.param_types.size()) {
            diag.error(
                span,
                std::format(
                    "function `{}` expects {} argument(s), got {}",
                    name, sig.param_types.size(), call.args.size()
                )
            );
        } else {
            diag.error(
                span,
                std::format(
                    "function `{}` expects {} to {} argument(s), got {}",
                    name, sig.required_params, sig.param_types.size(), call.args.size()
                )
            );
        }
        return sig.return_type;
    }

    for (std::size_t i = 0; i < call.args.size(); ++i) {
        Type arg_type = check_expr(*call.args[i], diag);
        if (!is_assignable(sig.param_types[i], arg_type)) {
            diag.error(
                call.args[i]->span,
                std::format(
                    "argument {} of `{}` expects `{}`, got `{}`",
                    i + 1, name, sig.param_types[i].to_string(), arg_type.to_string()
                )
            );
        }
    }

    return sig.return_type;
}

Type TypeChecker::check_method_call(
    const Type& receiver,
    const std::string& method_name,
    const std::vector<ExprPtr>& args,
    SourceSpan span,
    DiagnosticEngine& diag,
    bool allow_failable_call
) {
    // Built-in string methods: .len(), .is_empty(), .contains(s), .starts_with(s), .ends_with(s),
    // .trim(), .to_upper(), .to_lower(), .replace(a, b), .split(sep)
    if (receiver.kind == TypeKind::String) {
        if (method_name == "len") {
            if (!args.empty()) diag.error(span, "`len` expects 0 arguments");
            return Type::make_int();
        }
        if (method_name == "is_empty") {
            if (!args.empty()) diag.error(span, "`is_empty` expects 0 arguments");
            return Type::make_bool();
        }
        if (method_name == "contains" || method_name == "starts_with" || method_name == "ends_with") {
            if (args.size() != 1) {
                diag.error(span, std::format("`{}` expects 1 `string` argument, got {}", method_name, args.size()));
                return Type::make_bool();
            }
            Type at = check_expr(*args[0], diag);
            if (!at.is_error() && at.kind != TypeKind::String) {
                diag.error(args[0]->span, std::format("`{}` expects `string`, got `{}`", method_name, at.to_string()));
            }
            return Type::make_bool();
        }
        if (method_name == "trim" || method_name == "to_upper" || method_name == "to_lower") {
            if (!args.empty()) diag.error(span, std::format("`{}` expects 0 arguments", method_name));
            return Type::make_string();
        }
        if (method_name == "replace") {
            if (args.size() != 2) {
                diag.error(span, std::format("`replace` expects 2 `string` arguments, got {}", args.size()));
                return Type::make_string();
            }
            for (const auto& a : args) {
                Type at = check_expr(*a, diag);
                if (!at.is_error() && at.kind != TypeKind::String) {
                    diag.error(a->span, std::format("`replace` expects `string`, got `{}`", at.to_string()));
                }
            }
            return Type::make_string();
        }
        if (method_name == "split") {
            if (args.size() != 1) {
                diag.error(span, std::format("`split` expects 1 `string` separator, got {}", args.size()));
                return Type::make_list("string");
            }
            Type at = check_expr(*args[0], diag);
            if (!at.is_error() && at.kind != TypeKind::String) {
                diag.error(args[0]->span, std::format("`split` expects `string`, got `{}`", at.to_string()));
            }
            return Type::make_list("string");
        }
        diag.error(span, std::format("type `string` has no method `{}`", method_name));
        return Type::make_error();
    }

    // Built-in list methods: .push(elem), .pop(), .len(), .is_empty(), .clear(), .remove_at(idx), .contains(val)
    if (receiver.kind == TypeKind::List) {
        Type elem_t = receiver.element_type.empty()
            ? Type::make_error()
            : resolve_type_name(receiver.element_type, span, &diag);

        if (method_name == "push") {
            if (args.size() != 1) {
                diag.error(span, std::format("`push` expects 1 argument, got {}", args.size()));
                return Type::make_void();
            }
            Type arg_t = check_expr(*args[0], diag);
            if (!elem_t.is_error() && !is_assignable(elem_t, arg_t)) {
                diag.error(
                    args[0]->span,
                    std::format("cannot push `{}` into `{}`", arg_t.to_string(), receiver.to_string())
                );
            }
            return Type::make_void();
        }
        if (method_name == "pop") {
            if (!args.empty()) {
                diag.error(span, "`pop` expects 0 arguments");
            }
            return elem_t;
        }
        if (method_name == "len") {
            if (!args.empty()) {
                diag.error(span, "`len` expects 0 arguments");
            }
            return Type::make_int();
        }
        if (method_name == "is_empty") {
            if (!args.empty()) {
                diag.error(span, "`is_empty` expects 0 arguments");
            }
            return Type::make_bool();
        }
        if (method_name == "clear") {
            if (!args.empty()) diag.error(span, "`clear` expects 0 arguments");
            return Type::make_void();
        }
        if (method_name == "remove_at") {
            if (args.size() != 1) {
                diag.error(span, std::format("`remove_at` expects 1 `int` index, got {}", args.size()));
                return elem_t;
            }
            Type idx_t = check_expr(*args[0], diag);
            if (!idx_t.is_error() && idx_t.kind != TypeKind::Int) {
                diag.error(args[0]->span, std::format("`remove_at` index must be `int`, got `{}`", idx_t.to_string()));
            }
            return elem_t;
        }
        if (method_name == "contains") {
            if (args.size() != 1) {
                diag.error(span, std::format("`contains` expects 1 argument, got {}", args.size()));
                return Type::make_bool();
            }
            Type at = check_expr(*args[0], diag);
            if (!elem_t.is_error() && !is_assignable(elem_t, at)) {
                diag.error(args[0]->span, std::format("`contains` expects `{}`, got `{}`", elem_t.to_string(), at.to_string()));
            }
            return Type::make_bool();
        }
        diag.error(span, std::format("list `{}` has no method `{}`", receiver.to_string(), method_name));
        return Type::make_error();
    }

    // Built-in Verse-style Map methods: failable `.get(k)` (<decides>!), `.set(k, v)`, `.has(k)`, `.remove(k)`, `.len()`, `.is_empty()`
    if (receiver.kind == TypeKind::Map) {
        Type key_t = receiver.key_type.empty() ? Type::make_error() : resolve_type_name(receiver.key_type, span, &diag);
        Type val_t = receiver.element_type.empty() ? Type::make_error() : resolve_type_name(receiver.element_type, span, &diag);

        if (method_name == "get") {
            if (!allow_failable_call) {
                diag.error(
                    span,
                    "map lookup `.get(key)` has `<decides>` effect and may fail if key is missing",
                    "use `m.get(key)?` inside a `<decides>` function, or `if let v = m.get(key) { ... }`"
                );
            }
            if (args.size() != 1) {
                diag.error(span, std::format("`get` expects 1 key argument, got {}", args.size()));
                return val_t;
            }
            Type arg_t = check_expr(*args[0], diag);
            if (!key_t.is_error() && !is_assignable(key_t, arg_t)) {
                diag.error(args[0]->span, std::format("map key expects `{}`, got `{}`", key_t.to_string(), arg_t.to_string()));
            }
            return val_t;
        }
        if (method_name == "set") {
            if (args.size() != 2) {
                diag.error(span, std::format("`set` expects 2 arguments (key, value), got {}", args.size()));
                return Type::make_void();
            }
            Type kt = check_expr(*args[0], diag);
            Type vt = check_expr(*args[1], diag);
            if (!key_t.is_error() && !is_assignable(key_t, kt)) {
                diag.error(args[0]->span, std::format("map key expects `{}`, got `{}`", key_t.to_string(), kt.to_string()));
            }
            if (!val_t.is_error() && !is_assignable(val_t, vt)) {
                diag.error(args[1]->span, std::format("map value expects `{}`, got `{}`", val_t.to_string(), vt.to_string()));
            }
            return Type::make_void();
        }
        if (method_name == "has" || method_name == "remove") {
            if (args.size() != 1) {
                diag.error(span, std::format("`{}` expects 1 key argument, got {}", method_name, args.size()));
                return Type::make_bool();
            }
            Type kt = check_expr(*args[0], diag);
            if (!key_t.is_error() && !is_assignable(key_t, kt)) {
                diag.error(args[0]->span, std::format("map key expects `{}`, got `{}`", key_t.to_string(), kt.to_string()));
            }
            return Type::make_bool();
        }
        if (method_name == "len") {
            if (!args.empty()) diag.error(span, "`len` expects 0 arguments");
            return Type::make_int();
        }
        if (method_name == "is_empty") {
            if (!args.empty()) diag.error(span, "`is_empty` expects 0 arguments");
            return Type::make_bool();
        }
        if (method_name == "clear") {
            if (!args.empty()) diag.error(span, "`clear` expects 0 arguments");
            return Type::make_void();
        }
        if (method_name == "keys") {
            if (!args.empty()) diag.error(span, "`keys` expects 0 arguments");
            return Type::make_list(receiver.key_type);
        }
        if (method_name == "values") {
            if (!args.empty()) diag.error(span, "`values` expects 0 arguments");
            return Type::make_list(receiver.element_type);
        }
        diag.error(span, std::format("map `{}` has no method `{}`", receiver.to_string(), method_name));
        return Type::make_error();
    }

    // Built-in `Weak<T>` methods: `.get() -> T?` and `.is_alive() -> bool`
    if (receiver.kind == TypeKind::Weak) {
        if (method_name == "get") {
            if (!args.empty()) diag.error(span, "`Weak.get()` expects 0 arguments");
            return Type::make_optional(receiver.element_type);
        }
        if (method_name == "is_alive") {
            if (!args.empty()) diag.error(span, "`Weak.is_alive()` expects 0 arguments");
            return Type::make_bool();
        }
        diag.error(span, std::format("type `{}` has no method `{}`", receiver.to_string(), method_name));
        return Type::make_error();
    }

    // Polymorphic method dispatch on an `interface` type!
    if (receiver.kind == TypeKind::Interface) {
        auto iit = interfaces_.find(receiver.name);
        if (iit == interfaces_.end()) return Type::make_error();
        auto mit = iit->second.find(method_name);
        if (mit == iit->second.end()) {
            diag.error(span, std::format("interface `{}` has no method `{}`", receiver.name, method_name));
            return Type::make_error();
        }
        const FunctionSig& sig = mit->second;
        if (sig.decides && !allow_failable_call) {
            diag.error(span, std::format("interface method `{}.{}` has `<decides>` effect", receiver.name, method_name));
        }
        if (sig.suspends && !in_suspends_) {
            diag.error(span, std::format("interface method `{}.{}` has `<suspends>` effect", receiver.name, method_name));
        }
        if (args.size() != sig.param_types.size()) {
            diag.error(span, std::format("method `{}.{}` expects {} argument(s), got {}", receiver.name, method_name, sig.param_types.size(), args.size()));
            return sig.return_type;
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            Type arg_t = check_expr(*args[i], diag);
            if (!is_assignable(sig.param_types[i], arg_t)) {
                diag.error(args[i]->span, std::format("argument {} of `{}.{}` expects `{}`, got `{}`", i + 1, receiver.name, method_name, sig.param_types[i].to_string(), arg_t.to_string()));
            }
        }
        return sig.return_type;
    }

    if (!receiver.is_user_type()) {
        diag.error(span, std::format("type `{}` has no method `{}`", receiver.to_string(), method_name));
        return Type::make_error();
    }

    const auto* tdef = lookup_type_def(receiver.name);
    if (!tdef) {
        return Type::make_error();
    }

    auto mit = tdef->methods.find(method_name);
    if (mit == tdef->methods.end()) {
        diag.error(span, std::format("type `{}` has no method `{}`", receiver.name, method_name));
        return Type::make_error();
    }

    const FunctionSig& sig = mit->second;
    if (sig.decides && !allow_failable_call) {
        diag.error(
            span,
            std::format("method `{}.{}` has `<decides>` effect and may fail", receiver.name, method_name),
            std::format("use `.{}(...)?` inside `<decides>`, or handle it with `if let`", method_name)
        );
    }
    if (sig.suspends && !in_suspends_) {
        diag.error(
            span,
            std::format("method `{}.{}` has `<suspends>` effect and can only be called inside a `<suspends>` function", receiver.name, method_name),
            std::format("add `<suspends>` to the enclosing function, or launch it with `spawn obj.{}(...)`", method_name)
        );
    }

    if (args.size() < sig.required_params || args.size() > sig.param_types.size()) {
        if (sig.required_params == sig.param_types.size()) {
            diag.error(
                span,
                std::format(
                    "method `{}.{}` expects {} argument(s), got {}",
                    receiver.name, method_name, sig.param_types.size(), args.size()
                )
            );
        } else {
            diag.error(
                span,
                std::format(
                    "method `{}.{}` expects {} to {} argument(s), got {}",
                    receiver.name, method_name, sig.required_params, sig.param_types.size(), args.size()
                )
            );
        }
        return sig.return_type;
    }

    for (std::size_t i = 0; i < args.size(); ++i) {
        Type arg_type = check_expr(*args[i], diag);
        if (!is_assignable(sig.param_types[i], arg_type)) {
            diag.error(
                args[i]->span,
                std::format(
                    "argument {} of `{}.{}` expects `{}`, got `{}`",
                    i + 1, receiver.name, method_name, sig.param_types[i].to_string(), arg_type.to_string()
                )
            );
        }
    }

    return sig.return_type;
}

} // namespace nox
