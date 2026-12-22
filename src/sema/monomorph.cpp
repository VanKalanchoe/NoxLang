#include "nox/monomorph.hpp"

#include <algorithm>
#include <format>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

using SubstMap = std::unordered_map<std::string, TypeExpr>;

std::string sanitize_type_fragment(const TypeExpr& te) {
    std::string raw = te.name;
    if (te.optional) raw += "_opt";
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            out.push_back(c);
        } else if (c == '[') {
            out += "L_";
        } else if (c == ']') {
            out += "_R";
        } else if (c == '?') {
            out += "_opt";
        } else if (c == ',') {
            out += "_";
        } else if (c == ' ') {
            // skip
        } else {
            out.push_back('_');
        }
    }
    return out;
}

} // namespace

std::string mangle_generic_name(const std::string& base, const std::vector<TypeExpr>& args) {
    std::string out = base;
    for (const auto& a : args) {
        out += "__";
        out += sanitize_type_fragment(a);
    }
    return out;
}

namespace {

TypeExpr clone_type_expr(const TypeExpr& te, const SubstMap& subst) {
    if (!te.is_list && !te.is_map && !te.is_func && !te.is_weak && te.type_args.empty()) {
        if (auto it = subst.find(te.name); it != subst.end()) {
            TypeExpr res = it->second;
            if (te.optional) res.optional = true;
            res.span = te.span;
            return res;
        }
    }

    TypeExpr out = te;
    if (out.is_list) {
        if (auto it = subst.find(out.element_type); it != subst.end()) {
            out.element_type = it->second.name + (it->second.optional ? "?" : "");
            out.name = "[" + out.element_type + "]";
        }
    } else if (out.is_weak) {
        if (auto it = subst.find(out.element_type); it != subst.end()) {
            out.element_type = it->second.name;
            out.name = "Weak<" + out.element_type + ">";
        }
    } else if (out.is_map) {
        if (auto kit = subst.find(out.key_type); kit != subst.end()) {
            out.key_type = kit->second.name;
        }
        if (auto vit = subst.find(out.element_type); vit != subst.end()) {
            out.element_type = vit->second.name + (vit->second.optional ? "?" : "");
        }
        out.name = std::format("Map<{}, {}>", out.key_type, out.element_type);
    } else if (out.is_func) {
        for (auto& pt : out.param_types) {
            pt = clone_type_expr(pt, subst);
        }
        if (out.func_return_type) {
            out.func_return_type = std::make_shared<TypeExpr>(clone_type_expr(*out.func_return_type, subst));
        }
    } else if (!out.type_args.empty()) {
        for (auto& ta : out.type_args) {
            ta = clone_type_expr(ta, subst);
        }
        out.name = mangle_generic_name(out.generic_base, out.type_args);
    }
    return out;
}

ExprPtr clone_expr(const Expr& expr, const SubstMap& subst);
StmtPtr clone_stmt(const Stmt& stmt, const SubstMap& subst);

BlockExpr clone_block(const BlockExpr& blk, const SubstMap& subst) {
    BlockExpr out;
    out.statements.reserve(blk.statements.size());
    for (const auto& s : blk.statements) {
        out.statements.push_back(clone_stmt(*s, subst));
    }
    if (blk.tail_expr) {
        out.tail_expr = clone_expr(*blk.tail_expr, subst);
    }
    return out;
}

Param clone_param(const Param& p, const SubstMap& subst) {
    return Param{
        .name = p.name,
        .type = p.type ? std::optional<TypeExpr>(clone_type_expr(*p.type, subst)) : std::nullopt,
        .default_value = p.default_value ? clone_expr(*p.default_value, subst) : nullptr,
        .span = p.span,
    };
}

FuncDeclStmt clone_func(const FuncDeclStmt& f, const SubstMap& subst) {
    FuncDeclStmt out;
    out.attributes = f.attributes;
    out.name = f.name;
    out.type_params = f.type_params;
    for (const auto& p : f.params) out.params.push_back(clone_param(p, subst));
    out.effects = f.effects;
    if (f.return_type) out.return_type = clone_type_expr(*f.return_type, subst);
    out.body = clone_block(f.body, subst);
    out.span = f.span;
    return out;
}

ExprPtr clone_expr(const Expr& expr, const SubstMap& subst) {
    Expr::Node node = std::visit(
        Overloaded{
            [&](const IntLiteralExpr& e) -> Expr::Node { return e; },
            [&](const FloatLiteralExpr& e) -> Expr::Node { return e; },
            [&](const BoolLiteralExpr& e) -> Expr::Node { return e; },
            [&](const NoneLiteralExpr& e) -> Expr::Node { return e; },
            [&](const StringLiteralExpr& e) -> Expr::Node { return e; },
            [&](const SelfExpr& e) -> Expr::Node { return e; },
            [&](const IdentifierExpr& e) -> Expr::Node { return e; },
            [&](const EnumVariantExpr& e) -> Expr::Node { return e; },
            [&](const InterpolatedStringExpr& e) -> Expr::Node {
                InterpolatedStringExpr o;
                o.formats = e.formats;
                for (const auto& p : e.parts) o.parts.push_back(clone_expr(*p, subst));
                return o;
            },
            [&](const ListLiteralExpr& e) -> Expr::Node {
                ListLiteralExpr o;
                for (const auto& el : e.elements) o.elements.push_back(clone_expr(*el, subst));
                return o;
            },
            [&](const MapLiteralExpr& e) -> Expr::Node {
                MapLiteralExpr o;
                for (const auto& [k, v] : e.entries) o.entries.emplace_back(clone_expr(*k, subst), clone_expr(*v, subst));
                return o;
            },
            [&](const RangeExpr& e) -> Expr::Node {
                return RangeExpr{clone_expr(*e.start, subst), clone_expr(*e.end, subst)};
            },
            [&](const MemberExpr& e) -> Expr::Node {
                return MemberExpr{clone_expr(*e.object, subst), e.member};
            },
            [&](const SafeMemberExpr& e) -> Expr::Node {
                return SafeMemberExpr{clone_expr(*e.object, subst), e.member};
            },
            [&](const CoalesceExpr& e) -> Expr::Node {
                return CoalesceExpr{clone_expr(*e.left, subst), clone_expr(*e.right, subst)};
            },
            [&](const IndexExpr& e) -> Expr::Node {
                return IndexExpr{clone_expr(*e.object, subst), clone_expr(*e.index, subst)};
            },
            [&](const UnaryExpr& e) -> Expr::Node {
                return UnaryExpr{e.op, clone_expr(*e.operand, subst)};
            },
            [&](const TryExpr& e) -> Expr::Node {
                return TryExpr{clone_expr(*e.operand, subst)};
            },
            [&](const BinaryExpr& e) -> Expr::Node {
                return BinaryExpr{e.op, clone_expr(*e.left, subst), clone_expr(*e.right, subst)};
            },
            [&](const AssignExpr& e) -> Expr::Node {
                return AssignExpr{clone_expr(*e.target, subst), e.op, clone_expr(*e.value, subst)};
            },
            [&](const CallExpr& e) -> Expr::Node {
                CallExpr o;
                o.callee = clone_expr(*e.callee, subst);
                for (const auto& a : e.args) o.args.push_back(clone_expr(*a, subst));
                for (const auto& ta : e.type_args) o.type_args.push_back(clone_type_expr(ta, subst));
                return o;
            },
            [&](const BlockExpr& e) -> Expr::Node {
                return clone_block(e, subst);
            },
            [&](const IfExpr& e) -> Expr::Node {
                return IfExpr{
                    clone_expr(*e.condition, subst),
                    clone_block(e.then_branch, subst),
                    e.else_branch ? std::optional<ExprPtr>(clone_expr(**e.else_branch, subst)) : std::nullopt,
                };
            },
            [&](const IfLetExpr& e) -> Expr::Node {
                return IfLetExpr{
                    e.binding_name,
                    clone_expr(*e.failable_expr, subst),
                    clone_block(e.then_branch, subst),
                    e.else_branch ? std::optional<ExprPtr>(clone_expr(**e.else_branch, subst)) : std::nullopt,
                };
            },
            [&](const MatchExpr& e) -> Expr::Node {
                MatchExpr o;
                o.subject = clone_expr(*e.subject, subst);
                for (const auto& arm : e.arms) {
                    o.arms.push_back(MatchArm{
                        arm.pattern ? std::optional<ExprPtr>(clone_expr(**arm.pattern, subst)) : std::nullopt,
                        arm.bindings,
                        clone_expr(*arm.body, subst),
                        arm.span,
                    });
                }
                return o;
            },
            [&](const AwaitExpr& e) -> Expr::Node {
                return AwaitExpr{clone_expr(*e.signal_expr, subst)};
            },
            [&](const SpawnExpr& e) -> Expr::Node {
                return SpawnExpr{clone_expr(*e.body, subst), e.is_branch};
            },
            [&](const ConcurrencyExpr& e) -> Expr::Node {
                ConcurrencyExpr o;
                o.kind = e.kind;
                for (const auto& b : e.branches) o.branches.push_back(clone_stmt(*b, subst));
                return o;
            },
            [&](const LambdaExpr& e) -> Expr::Node {
                LambdaExpr o;
                for (const auto& p : e.params) o.params.push_back(clone_param(p, subst));
                if (e.return_type) o.return_type = clone_type_expr(*e.return_type, subst);
                o.body = clone_expr(*e.body, subst);
                return o;
            },
        },
        expr.node
    );
    return std::make_unique<Expr>(Expr{.span = expr.span, .node = std::move(node)});
}

StmtPtr clone_stmt(const Stmt& stmt, const SubstMap& subst) {
    Stmt::Node node = std::visit(
        Overloaded{
            [&](const ImportStmt& s) -> Stmt::Node { return s; },
            [&](const BreakStmt& s) -> Stmt::Node { return s; },
            [&](const ContinueStmt& s) -> Stmt::Node { return s; },
            [&](const EnumDeclStmt& s) -> Stmt::Node { return s; },
            [&](const InterfaceDeclStmt& s) -> Stmt::Node {
                InterfaceDeclStmt o;
                o.name = s.name;
                for (const auto& m : s.methods) {
                    InterfaceMethodSig ms;
                    ms.name = m.name;
                    for (const auto& p : m.params) ms.params.push_back(clone_param(p, subst));
                    ms.effects = m.effects;
                    if (m.return_type) ms.return_type = clone_type_expr(*m.return_type, subst);
                    ms.span = m.span;
                    o.methods.push_back(std::move(ms));
                }
                return o;
            },
            [&](const VarDeclStmt& s) -> Stmt::Node {
                return VarDeclStmt{
                    s.is_mutable,
                    s.name,
                    s.type ? std::optional<TypeExpr>(clone_type_expr(*s.type, subst)) : std::nullopt,
                    clone_expr(*s.initializer, subst),
                };
            },
            [&](const FuncDeclStmt& s) -> Stmt::Node {
                return clone_func(s, subst);
            },
            [&](const TypeDeclStmt& s) -> Stmt::Node {
                TypeDeclStmt o;
                o.attributes = s.attributes;
                o.kind = s.kind;
                o.name = s.name;
                o.type_params = s.type_params;
                o.interfaces = s.interfaces;
                for (const auto& f : s.fields) {
                    o.fields.push_back(FieldDecl{
                        f.attributes,
                        f.export_meta,
                        f.is_mutable,
                        f.name,
                        clone_type_expr(f.type, subst),
                        f.default_value ? clone_expr(*f.default_value, subst) : nullptr,
                        f.span,
                    });
                }
                for (const auto& sig : s.signals) {
                    SignalDecl sd;
                    sd.name = sig.name;
                    for (const auto& p : sig.params) sd.params.push_back(clone_param(p, subst));
                    sd.span = sig.span;
                    o.signals.push_back(std::move(sd));
                }
                for (const auto& m : s.methods) o.methods.push_back(clone_func(m, subst));
                return o;
            },
            [&](const ReturnStmt& s) -> Stmt::Node {
                return ReturnStmt{s.value ? clone_expr(*s.value, subst) : nullptr};
            },
            [&](const WhileStmt& s) -> Stmt::Node {
                return WhileStmt{clone_expr(*s.condition, subst), clone_block(s.body, subst)};
            },
            [&](const LoopStmt& s) -> Stmt::Node {
                return LoopStmt{clone_block(s.body, subst)};
            },
            [&](const ForStmt& s) -> Stmt::Node {
                return ForStmt{s.var_name, clone_expr(*s.iterable, subst), clone_block(s.body, subst)};
            },
            [&](const DeferStmt& s) -> Stmt::Node {
                return DeferStmt{clone_block(s.body, subst)};
            },
            [&](const ExprStmt& s) -> Stmt::Node {
                return ExprStmt{clone_expr(*s.expr, subst), s.has_semicolon};
            },
        },
        stmt.node
    );
    return std::make_unique<Stmt>(Stmt{.span = stmt.span, .node = std::move(node)});
}

class Monomorphizer {
public:
    Monomorphizer(Program& prog, DiagnosticEngine& diag) : prog_(prog), diag_(diag) {}

    void run() {
        for (const auto& stmt : prog_.statements) {
            if (const auto* id = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
                known_interfaces_.insert(id->name);
            } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                type_interfaces_[td->name] = td->interfaces;
                if (!td->type_params.empty()) generic_types_[td->name] = td;
                else existing_types_.insert(td->name);
            } else if (const auto* fd = std::get_if<FuncDeclStmt>(&stmt->node)) {
                if (!fd->type_params.empty()) generic_funcs_[fd->name] = fd;
                else existing_funcs_.insert(fd->name);
            }
        }
        if (generic_types_.empty() && generic_funcs_.empty()) {
            return;
        }

        // Fixed-point loop to handle nested generic instantiations (e.g. `Pool<Pair<int, string>>`)
        for (std::size_t idx = 0; idx < prog_.statements.size(); ++idx) {
            auto& stmt = prog_.statements[idx];
            if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node); td && !td->type_params.empty()) continue;
            if (const auto* fd = std::get_if<FuncDeclStmt>(&stmt->node); fd && !fd->type_params.empty()) continue;
            visit_stmt(*stmt);
        }

        // Insert specialized type declarations BEFORE functions/top-level code that use them
        if (!generated_stmts_.empty()) {
            std::vector<StmtPtr> combined;
            combined.reserve(generated_stmts_.size() + prog_.statements.size());
            for (auto& g : generated_stmts_) {
                if (std::holds_alternative<TypeDeclStmt>(g->node)) {
                    combined.push_back(std::move(g));
                }
            }
            for (auto& g : generated_stmts_) {
                if (g && !std::holds_alternative<TypeDeclStmt>(g->node)) {
                    combined.push_back(std::move(g));
                }
            }
            for (auto& s : prog_.statements) {
                combined.push_back(std::move(s));
            }
            prog_.statements = std::move(combined);
        }
    }

private:
    void check_constraints(
        const std::string& base,
        const std::vector<std::string>& type_params,
        const std::unordered_map<std::string, std::string>& constraints,
        const std::vector<TypeExpr>& args,
        SourceSpan span
    ) {
        for (std::size_t i = 0; i < type_params.size() && i < args.size(); ++i) {
            auto cit = constraints.find(type_params[i]);
            if (cit == constraints.end()) continue;
            const std::string& req_iface = cit->second;
            if (!known_interfaces_.contains(req_iface)) {
                diag_.error(span, std::format("unknown interface constraint `{}` on generic `{}`", req_iface, base));
                continue;
            }
            const std::string& arg_name = args[i].name;
            if (arg_name == req_iface) continue;
            auto tit = type_interfaces_.find(arg_name);
            const bool satisfies = (tit != type_interfaces_.end()) &&
                (std::find(tit->second.begin(), tit->second.end(), req_iface) != tit->second.end());
            if (!satisfies) {
                diag_.error(
                    span,
                    std::format(
                        "type argument `{}` does not satisfy constraint `{}: {}` on `{}`",
                        arg_name, type_params[i], req_iface, base
                    ),
                    std::format("declare `class {} : {} {{ ... }}` to implement `{}`", arg_name, req_iface, req_iface)
                );
            }
        }
    }

    void instantiate_type(const std::string& base, const std::vector<TypeExpr>& args, SourceSpan span) {
        auto it = generic_types_.find(base);
        if (it == generic_types_.end()) return;
        const TypeDeclStmt* tmpl = it->second;
        if (args.size() != tmpl->type_params.size()) {
            diag_.error(span, std::format("generic type `{}` expects {} type argument(s), got {}", base, tmpl->type_params.size(), args.size()));
            return;
        }
        check_constraints(base, tmpl->type_params, tmpl->type_constraints, args, span);
        const std::string mangled = mangle_generic_name(base, args);
        if (existing_types_.contains(mangled)) return;
        existing_types_.insert(mangled);
        type_interfaces_[mangled] = tmpl->interfaces;

        SubstMap subst;
        for (std::size_t i = 0; i < args.size(); ++i) {
            subst[tmpl->type_params[i]] = args[i];
        }

        TypeDeclStmt spec;
        spec.attributes = tmpl->attributes;
        spec.kind = tmpl->kind;
        spec.name = mangled;
        spec.interfaces = tmpl->interfaces;
        for (const auto& f : tmpl->fields) {
            spec.fields.push_back(FieldDecl{
                f.attributes,
                f.export_meta,
                f.is_mutable,
                f.name,
                clone_type_expr(f.type, subst),
                f.default_value ? clone_expr(*f.default_value, subst) : nullptr,
                f.span,
            });
        }
        for (const auto& sig : tmpl->signals) {
            SignalDecl sd;
            sd.name = sig.name;
            for (const auto& p : sig.params) sd.params.push_back(clone_param(p, subst));
            sd.span = sig.span;
            spec.signals.push_back(std::move(sd));
        }
        for (const auto& m : tmpl->methods) {
            spec.methods.push_back(clone_func(m, subst));
        }
        auto stmt_ptr = std::make_unique<Stmt>(Stmt{.span = span, .node = std::move(spec)});
        visit_stmt(*stmt_ptr);
        generated_stmts_.push_back(std::move(stmt_ptr));
    }

    void instantiate_func(const std::string& base, const std::vector<TypeExpr>& args, SourceSpan span) {
        auto it = generic_funcs_.find(base);
        if (it == generic_funcs_.end()) return;
        const FuncDeclStmt* tmpl = it->second;
        if (args.size() != tmpl->type_params.size()) {
            diag_.error(span, std::format("generic function `{}` expects {} type argument(s), got {}", base, tmpl->type_params.size(), args.size()));
            return;
        }
        check_constraints(base, tmpl->type_params, tmpl->type_constraints, args, span);
        const std::string mangled = mangle_generic_name(base, args);
        if (existing_funcs_.contains(mangled)) return;
        existing_funcs_.insert(mangled);

        SubstMap subst;
        for (std::size_t i = 0; i < args.size(); ++i) {
            subst[tmpl->type_params[i]] = args[i];
        }
        FuncDeclStmt spec = clone_func(*tmpl, subst);
        spec.name = mangled;
        spec.type_params.clear();
        auto stmt_ptr = std::make_unique<Stmt>(Stmt{.span = span, .node = std::move(spec)});
        visit_stmt(*stmt_ptr);
        generated_stmts_.push_back(std::move(stmt_ptr));
    }

    void visit_type_expr(TypeExpr& te) {
        if (!te.type_args.empty()) {
            for (auto& ta : te.type_args) visit_type_expr(ta);
            instantiate_type(te.generic_base, te.type_args, te.span);
            te.name = mangle_generic_name(te.generic_base, te.type_args);
        }
        if (te.is_func) {
            for (auto& pt : te.param_types) visit_type_expr(pt);
            if (te.func_return_type) visit_type_expr(*te.func_return_type);
        }
    }

    void visit_block(BlockExpr& blk) {
        for (auto& s : blk.statements) visit_stmt(*s);
        if (blk.tail_expr) visit_expr(*blk.tail_expr);
    }

    void visit_stmt(Stmt& stmt) {
        std::visit(
            Overloaded{
                [&](ImportStmt&) {},
                [&](BreakStmt&) {},
                [&](ContinueStmt&) {},
                [&](EnumDeclStmt& s) {
                    for (auto& [_, pts] : s.variant_payloads) {
                        for (auto& pt : pts) visit_type_expr(pt);
                    }
                },
                [&](InterfaceDeclStmt&) {},
                [&](VarDeclStmt& s) {
                    if (s.type) visit_type_expr(*s.type);
                    if (s.initializer) visit_expr(*s.initializer);
                },
                [&](FuncDeclStmt& s) {
                    for (auto& p : s.params) {
                        if (p.type) visit_type_expr(*p.type);
                        if (p.default_value) visit_expr(*p.default_value);
                    }
                    if (s.return_type) visit_type_expr(*s.return_type);
                    visit_block(s.body);
                },
                [&](TypeDeclStmt& s) {
                    for (auto& f : s.fields) {
                        visit_type_expr(f.type);
                        if (f.default_value) visit_expr(*f.default_value);
                    }
                    for (auto& m : s.methods) {
                        for (auto& p : m.params) {
                            if (p.type) visit_type_expr(*p.type);
                            if (p.default_value) visit_expr(*p.default_value);
                        }
                        if (m.return_type) visit_type_expr(*m.return_type);
                        visit_block(m.body);
                    }
                },
                [&](ReturnStmt& s) { if (s.value) visit_expr(*s.value); },
                [&](WhileStmt& s) { visit_expr(*s.condition); visit_block(s.body); },
                [&](LoopStmt& s) { visit_block(s.body); },
                [&](ForStmt& s) { visit_expr(*s.iterable); visit_block(s.body); },
                [&](DeferStmt& s) { visit_block(s.body); },
                [&](ExprStmt& s) { visit_expr(*s.expr); },
            },
            stmt.node
        );
    }

    void visit_expr(Expr& expr) {
        std::visit(
            Overloaded{
                [&](IntLiteralExpr&) {},
                [&](FloatLiteralExpr&) {},
                [&](BoolLiteralExpr&) {},
                [&](NoneLiteralExpr&) {},
                [&](StringLiteralExpr&) {},
                [&](SelfExpr&) {},
                [&](IdentifierExpr&) {},
                [&](EnumVariantExpr&) {},
                [&](InterpolatedStringExpr& e) { for (auto& p : e.parts) visit_expr(*p); },
                [&](ListLiteralExpr& e) { for (auto& el : e.elements) visit_expr(*el); },
                [&](MapLiteralExpr& e) { for (auto& [k, v] : e.entries) { visit_expr(*k); visit_expr(*v); } },
                [&](RangeExpr& e) { visit_expr(*e.start); visit_expr(*e.end); },
                [&](MemberExpr& e) { visit_expr(*e.object); },
                [&](SafeMemberExpr& e) { visit_expr(*e.object); },
                [&](CoalesceExpr& e) { visit_expr(*e.left); visit_expr(*e.right); },
                [&](IndexExpr& e) { visit_expr(*e.object); visit_expr(*e.index); },
                [&](UnaryExpr& e) { visit_expr(*e.operand); },
                [&](TryExpr& e) { visit_expr(*e.operand); },
                [&](BinaryExpr& e) { visit_expr(*e.left); visit_expr(*e.right); },
                [&](AssignExpr& e) { visit_expr(*e.target); visit_expr(*e.value); },
                [&](CallExpr& e) {
                    if (!e.type_args.empty()) {
                        for (auto& ta : e.type_args) visit_type_expr(ta);
                        if (auto* id = std::get_if<IdentifierExpr>(&e.callee->node)) {
                            if (generic_types_.contains(id->name)) {
                                instantiate_type(id->name, e.type_args, expr.span);
                                id->name = mangle_generic_name(id->name, e.type_args);
                                e.type_args.clear();
                            } else if (generic_funcs_.contains(id->name)) {
                                instantiate_func(id->name, e.type_args, expr.span);
                                id->name = mangle_generic_name(id->name, e.type_args);
                                e.type_args.clear();
                            }
                        }
                    }
                    visit_expr(*e.callee);
                    for (auto& a : e.args) visit_expr(*a);
                },
                [&](BlockExpr& e) { visit_block(e); },
                [&](IfExpr& e) {
                    visit_expr(*e.condition);
                    visit_block(e.then_branch);
                    if (e.else_branch) visit_expr(**e.else_branch);
                },
                [&](IfLetExpr& e) {
                    visit_expr(*e.failable_expr);
                    visit_block(e.then_branch);
                    if (e.else_branch) visit_expr(**e.else_branch);
                },
                [&](MatchExpr& e) {
                    visit_expr(*e.subject);
                    for (auto& arm : e.arms) {
                        if (arm.pattern) visit_expr(**arm.pattern);
                        visit_expr(*arm.body);
                    }
                },
                [&](AwaitExpr& e) { visit_expr(*e.signal_expr); },
                [&](SpawnExpr& e) { visit_expr(*e.body); },
                [&](ConcurrencyExpr& e) { for (auto& b : e.branches) visit_stmt(*b); },
                [&](LambdaExpr& e) {
                    for (auto& p : e.params) if (p.type) visit_type_expr(*p.type);
                    if (e.return_type) visit_type_expr(*e.return_type);
                    visit_expr(*e.body);
                },
            },
            expr.node
        );
    }

    Program& prog_;
    DiagnosticEngine& diag_;
    std::unordered_map<std::string, const TypeDeclStmt*> generic_types_;
    std::unordered_map<std::string, const FuncDeclStmt*> generic_funcs_;
    std::unordered_set<std::string> existing_types_;
    std::unordered_set<std::string> existing_funcs_;
    std::unordered_set<std::string> known_interfaces_;
    std::unordered_map<std::string, std::vector<std::string>> type_interfaces_;
    std::vector<StmtPtr> generated_stmts_;
};

} // namespace

void monomorphize_program(Program& program, DiagnosticEngine& diagnostics) {
    Monomorphizer m(program, diagnostics);
    m.run();
}

} // namespace nox
