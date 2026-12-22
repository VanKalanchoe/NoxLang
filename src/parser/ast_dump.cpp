#include "nox/ast.hpp"

#include <format>
#include <string>
#include <variant>

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

void write_indent(std::string& out, int depth) {
    out.append(static_cast<std::size_t>(depth) * 2, ' ');
}

void dump_expr(const Expr& expr, int depth, std::string& out);
void dump_stmt(const Stmt& stmt, int depth, std::string& out);

void dump_block(const BlockExpr& block, int depth, std::string& out) {
    write_indent(out, depth);
    out += "Block\n";
    for (const auto& stmt : block.statements) {
        dump_stmt(*stmt, depth + 1, out);
    }
    if (block.tail_expr) {
        write_indent(out, depth + 1);
        out += "TailExpr\n";
        dump_expr(*block.tail_expr, depth + 2, out);
    }
}

void dump_func(const FuncDeclStmt& s, int depth, std::string& out) {
    write_indent(out, depth);
    for (const auto& attr : s.attributes) {
        out += std::format("@{} ", attr);
    }
    out += std::format("FuncDecl {}(", s.name);
    for (std::size_t i = 0; i < s.params.size(); ++i) {
        if (i > 0) out += ", ";
        out += s.params[i].name;
        if (s.params[i].type) {
            out += std::format(": {}", s.params[i].type->name);
        }
    }
    out += ")";
    for (const auto& eff : s.effects) {
        out += std::format(" <{}>", eff);
    }
    if (s.return_type) {
        out += std::format(" -> {}{}", s.return_type->name, s.return_type->optional ? "?" : "");
    }
    out += "\n";
    dump_block(s.body, depth + 1, out);
}

void dump_expr(const Expr& expr, int depth, std::string& out) {
    std::visit(
        Overloaded{
            [&](const IntLiteralExpr& e) {
                write_indent(out, depth);
                out += std::format("Int({})\n", e.value);
            },
            [&](const FloatLiteralExpr& e) {
                write_indent(out, depth);
                out += std::format("Float({})\n", e.value);
            },
            [&](const BoolLiteralExpr& e) {
                write_indent(out, depth);
                out += std::format("Bool({})\n", e.value ? "true" : "false");
            },
            [&](const NoneLiteralExpr&) {
                write_indent(out, depth);
                out += "None\n";
            },
            [&](const StringLiteralExpr& e) {
                write_indent(out, depth);
                out += std::format("String(\"{}\")\n", e.value);
            },
            [&](const InterpolatedStringExpr& e) {
                write_indent(out, depth);
                out += "InterpolatedString\n";
                for (const auto& p : e.parts) {
                    dump_expr(*p, depth + 1, out);
                }
            },
            [&](const ListLiteralExpr& e) {
                write_indent(out, depth);
                out += "List\n";
                for (const auto& elem : e.elements) {
                    dump_expr(*elem, depth + 1, out);
                }
            },
            [&](const MapLiteralExpr& e) {
                write_indent(out, depth);
                out += "Map\n";
                for (const auto& [k, v] : e.entries) {
                    dump_expr(*k, depth + 1, out);
                    dump_expr(*v, depth + 1, out);
                }
            },
            [&](const RangeExpr& e) {
                write_indent(out, depth);
                out += "Range(..)\n";
                dump_expr(*e.start, depth + 1, out);
                dump_expr(*e.end, depth + 1, out);
            },
            [&](const IdentifierExpr& e) {
                write_indent(out, depth);
                out += std::format("Ident({})\n", e.name);
            },
            [&](const SelfExpr&) {
                write_indent(out, depth);
                out += "Self\n";
            },
            [&](const MemberExpr& e) {
                write_indent(out, depth);
                out += std::format("Member(.{})\n", e.member);
                dump_expr(*e.object, depth + 1, out);
            },
            [&](const SafeMemberExpr& e) {
                write_indent(out, depth);
                out += std::format("SafeMember(?.{})\n", e.member);
                dump_expr(*e.object, depth + 1, out);
            },
            [&](const CoalesceExpr& e) {
                write_indent(out, depth);
                out += "Coalesce(?\?)\n";
                dump_expr(*e.left, depth + 1, out);
                dump_expr(*e.right, depth + 1, out);
            },
            [&](const IndexExpr& e) {
                write_indent(out, depth);
                out += "Index([])\n";
                dump_expr(*e.object, depth + 1, out);
                dump_expr(*e.index, depth + 1, out);
            },
            [&](const EnumVariantExpr& e) {
                write_indent(out, depth);
                out += std::format("Enum({}::{})\n", e.enum_name, e.variant_name);
            },
            [&](const UnaryExpr& e) {
                write_indent(out, depth);
                out += std::format("Unary({})\n", token_kind_name(e.op));
                dump_expr(*e.operand, depth + 1, out);
            },
            [&](const TryExpr& e) {
                write_indent(out, depth);
                out += "Try(?)\n";
                dump_expr(*e.operand, depth + 1, out);
            },
            [&](const BinaryExpr& e) {
                write_indent(out, depth);
                out += std::format("Binary({})\n", token_kind_name(e.op));
                dump_expr(*e.left, depth + 1, out);
                dump_expr(*e.right, depth + 1, out);
            },
            [&](const AssignExpr& e) {
                write_indent(out, depth);
                out += std::format("Assign({})\n", token_kind_name(e.op));
                dump_expr(*e.target, depth + 1, out);
                dump_expr(*e.value, depth + 1, out);
            },
            [&](const CallExpr& e) {
                write_indent(out, depth);
                out += "Call\n";
                dump_expr(*e.callee, depth + 1, out);
                for (const auto& arg : e.args) {
                    dump_expr(*arg, depth + 1, out);
                }
            },
            [&](const BlockExpr& e) {
                dump_block(e, depth, out);
            },
            [&](const IfExpr& e) {
                write_indent(out, depth);
                out += "If\n";
                dump_expr(*e.condition, depth + 1, out);
                dump_block(e.then_branch, depth + 1, out);
                if (e.else_branch) {
                    write_indent(out, depth + 1);
                    out += "Else\n";
                    dump_expr(**e.else_branch, depth + 2, out);
                }
            },
            [&](const IfLetExpr& e) {
                write_indent(out, depth);
                out += std::format("IfLet({})\n", e.binding_name);
                dump_expr(*e.failable_expr, depth + 1, out);
                dump_block(e.then_branch, depth + 1, out);
                if (e.else_branch) {
                    write_indent(out, depth + 1);
                    out += "Else\n";
                    dump_expr(**e.else_branch, depth + 2, out);
                }
            },
            [&](const MatchExpr& e) {
                write_indent(out, depth);
                out += "Match\n";
                dump_expr(*e.subject, depth + 1, out);
                for (const auto& arm : e.arms) {
                    write_indent(out, depth + 1);
                    out += arm.pattern ? "Arm\n" : "WildcardArm(_)\n";
                    if (arm.pattern) {
                        dump_expr(**arm.pattern, depth + 2, out);
                    }
                    dump_expr(*arm.body, depth + 2, out);
                }
            },
            [&](const AwaitExpr& e) {
                write_indent(out, depth);
                out += "Await\n";
                dump_expr(*e.signal_expr, depth + 1, out);
            },
            [&](const SpawnExpr& e) {
                write_indent(out, depth);
                out += e.is_branch ? "Branch\n" : "Spawn\n";
                dump_expr(*e.body, depth + 1, out);
            },
            [&](const ConcurrencyExpr& e) {
                write_indent(out, depth);
                const char* cname = (e.kind == ConcurrencyKind::Race) ? "Race\n"
                    : (e.kind == ConcurrencyKind::Sync ? "Sync\n" : "Rush\n");
                out += cname;
                for (const auto& b : e.branches) {
                    dump_stmt(*b, depth + 1, out);
                }
            },
            [&](const LambdaExpr& e) {
                write_indent(out, depth);
                out += "Lambda(";
                for (std::size_t i = 0; i < e.params.size(); ++i) {
                    if (i > 0) out += ", ";
                    out += e.params[i].name;
                }
                out += ")\n";
                dump_expr(*e.body, depth + 1, out);
            },
        },
        expr.node
    );
}

void dump_stmt(const Stmt& stmt, int depth, std::string& out) {
    std::visit(
        Overloaded{
            [&](const ImportStmt& s) {
                write_indent(out, depth);
                out += std::format("Import(\"{}\")\n", s.module_path);
            },
            [&](const VarDeclStmt& s) {
                write_indent(out, depth);
                out += std::format(
                    "{} {}{}\n",
                    s.is_mutable ? "VarDecl" : "LetDecl",
                    s.name,
                    s.type ? std::format(": {}{}", s.type->name, s.type->optional ? "?" : "") : ""
                );
                dump_expr(*s.initializer, depth + 1, out);
            },
            [&](const FuncDeclStmt& s) {
                dump_func(s, depth, out);
            },
            [&](const TypeDeclStmt& s) {
                write_indent(out, depth);
                const char* kind_str = "Struct";
                if (s.kind == TypeDeclKind::Class) kind_str = "Class";
                if (s.kind == TypeDeclKind::Component) kind_str = "Component";
                out += std::format("{}Decl {}\n", kind_str, s.name);
                for (const auto& f : s.fields) {
                    write_indent(out, depth + 1);
                    for (const auto& attr : f.attributes) {
                        out += std::format("@{} ", attr);
                    }
                    out += std::format("Field {} {}: {}\n", f.is_mutable ? "var" : "let", f.name, f.type.name);
                    if (f.default_value) {
                        dump_expr(*f.default_value, depth + 2, out);
                    }
                }
                for (const auto& sig : s.signals) {
                    write_indent(out, depth + 1);
                    out += std::format("Signal {}\n", sig.name);
                }
                for (const auto& m : s.methods) {
                    dump_func(m, depth + 1, out);
                }
            },
            [&](const InterfaceDeclStmt& s) {
                write_indent(out, depth);
                out += std::format("InterfaceDecl {}\n", s.name);
                for (const auto& m : s.methods) {
                    write_indent(out, depth + 1);
                    out += std::format("MethodSig {}\n", m.name);
                }
            },
            [&](const EnumDeclStmt& s) {
                write_indent(out, depth);
                out += std::format("EnumDecl {}\n", s.name);
                for (const auto& v : s.variants) {
                    write_indent(out, depth + 1);
                    out += std::format("Variant {}\n", v);
                }
            },
            [&](const ReturnStmt& s) {
                write_indent(out, depth);
                out += "Return\n";
                if (s.value) {
                    dump_expr(*s.value, depth + 1, out);
                }
            },
            [&](const WhileStmt& s) {
                write_indent(out, depth);
                out += "While\n";
                dump_expr(*s.condition, depth + 1, out);
                dump_block(s.body, depth + 1, out);
            },
            [&](const LoopStmt& s) {
                write_indent(out, depth);
                out += "Loop\n";
                dump_block(s.body, depth + 1, out);
            },
            [&](const ForStmt& s) {
                write_indent(out, depth);
                out += std::format("For {} in\n", s.var_name);
                dump_expr(*s.iterable, depth + 1, out);
                dump_block(s.body, depth + 1, out);
            },
            [&](const BreakStmt&) {
                write_indent(out, depth);
                out += "Break\n";
            },
            [&](const ContinueStmt&) {
                write_indent(out, depth);
                out += "Continue\n";
            },
            [&](const DeferStmt& s) {
                write_indent(out, depth);
                out += "Defer\n";
                dump_block(s.body, depth + 1, out);
            },
            [&](const ExprStmt& s) {
                write_indent(out, depth);
                out += "ExprStmt\n";
                dump_expr(*s.expr, depth + 1, out);
            },
        },
        stmt.node
    );
}

} // namespace

std::string dump_ast(const Program& program) {
    std::string out = "Program\n";
    for (const auto& stmt : program.statements) {
        dump_stmt(*stmt, 1, out);
    }
    return out;
}

} // namespace nox
