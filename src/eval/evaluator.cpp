#include "nox/eval.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <stdexcept>
#include <utility>

namespace nox {

namespace {

constexpr int kMaxCallDepth = 512;

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

struct RuntimeErrorSignal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Thrown when a Verse-style `<decides>` guard (`?`) fails; caught by `if let`.
struct FailureSignal {
    SourceSpan span{};
};

struct ReturnSignal {
    Value value;
    SourceSpan span{};
};

struct BreakSignal {
    SourceSpan span{};
};

struct ContinueSignal {
    SourceSpan span{};
};

bool values_equal(const Value& a, const Value& b) noexcept {
    if (a.is_number() && b.is_number()) {
        if (a.is_int() && b.is_int()) {
            return std::get<std::int64_t>(a.data) == std::get<std::int64_t>(b.data);
        }
        return a.as_double() == b.as_double();
    }
    return a == b;
}

Value coerce_if_needed(const Value& val, const std::string& target_type_name) {
    if (target_type_name == "float" && val.is_int()) {
        return Value{val.as_double()};
    }
    return val;
}

} // namespace

StructBox::StructBox(StructInstance inst)
    : ptr_(std::make_unique<StructInstance>(std::move(inst))) {}

StructBox::StructBox(const StructBox& other)
    : ptr_(std::make_unique<StructInstance>(*other.ptr_)) {}

StructBox& StructBox::operator=(const StructBox& other) {
    if (this != &other) {
        ptr_ = std::make_unique<StructInstance>(*other.ptr_);
    }
    return *this;
}

bool StructBox::operator==(const StructBox& other) const noexcept {
    if (ptr_->type_name != other.ptr_->type_name || ptr_->fields.size() != other.ptr_->fields.size()) {
        return false;
    }
    for (const auto& [k, v] : ptr_->fields) {
        auto it = other.ptr_->fields.find(k);
        if (it == other.ptr_->fields.end() || !values_equal(v, it->second)) {
            return false;
        }
    }
    return true;
}

bool Value::operator==(const Value& other) const noexcept {
    return data == other.data;
}

double Value::as_double() const noexcept {
    if (is_int()) {
        return static_cast<double>(std::get<std::int64_t>(data));
    }
    if (is_float()) {
        return std::get<double>(data);
    }
    return 0.0;
}

std::string Value::to_string() const {
    return std::visit(
        Overloaded{
            [](std::monostate) -> std::string { return "void"; },
            [](std::int64_t v) -> std::string { return std::to_string(v); },
            [](double v) -> std::string { return std::format("{:g}", v); },
            [](bool v) -> std::string { return v ? "true" : "false"; },
            [](const std::string& v) -> std::string { return v; },
            [](const StructBox& s) -> std::string {
                std::string out = s->type_name + "(";
                for (std::size_t i = 0; i < s->field_order.size(); ++i) {
                    if (i > 0) out += ", ";
                    const auto& fname = s->field_order[i];
                    out += fname + ": " + s->fields.at(fname).to_string();
                }
                out += ")";
                return out;
            },
            [](const std::shared_ptr<ClassInstance>& c) -> std::string {
                std::string out = c->type_name + " { ";
                for (std::size_t i = 0; i < c->field_order.size(); ++i) {
                    if (i > 0) out += ", ";
                    const auto& fname = c->field_order[i];
                    out += fname + ": " + c->fields.at(fname).to_string();
                }
                out += " }";
                return out;
            },
        },
        data
    );
}

std::string_view Value::type_name() const noexcept {
    if (is_void()) return "void";
    if (is_int()) return "int";
    if (is_float()) return "float";
    if (is_bool()) return "bool";
    if (is_string()) return "string";
    if (is_struct()) return std::get<StructBox>(data)->type_name;
    if (is_class()) return std::get<std::shared_ptr<ClassInstance>>(data)->type_name;
    return "unknown";
}

Environment::Environment(std::shared_ptr<Environment> parent) : parent_(std::move(parent)) {}

bool Environment::define(const std::string& name, Value value, bool is_mutable) {
    slots_[name] = VariableSlot{.value = std::move(value), .is_mutable = is_mutable};
    return true;
}

VariableSlot* Environment::lookup(const std::string& name) {
    if (auto it = slots_.find(name); it != slots_.end()) {
        return &it->second;
    }
    if (parent_) {
        return parent_->lookup(name);
    }
    return nullptr;
}

Evaluator::Evaluator(std::ostream& out)
    : out_(out), globals_(std::make_shared<Environment>()) {}

void Evaluator::runtime_error(SourceSpan span, std::string message, std::string hint) {
    if (active_diagnostics_) {
        active_diagnostics_->error(span, message, std::move(hint));
    }
    throw RuntimeErrorSignal(std::move(message));
}

std::expected<Value, std::string> Evaluator::execute_owned(
    const SourceFile& source,
    std::shared_ptr<const Program> program,
    DiagnosticEngine& diagnostics,
    bool invoke_main
) {
    owned_programs_.push_back(program);
    return execute(source, *program, diagnostics, invoke_main);
}

std::expected<Value, std::string> Evaluator::execute(
    const SourceFile& source,
    const Program& program,
    DiagnosticEngine& diagnostics,
    bool invoke_main
) {
    active_source_ = &source;
    active_diagnostics_ = &diagnostics;
    call_depth_ = 0;

    try {
        Value last_value{};

        // First pass: register all top-level types and functions so order doesn't matter.
        for (const auto& stmt : program.statements) {
            if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
                RuntimeTypeDef rtype{.decl = tdecl, .methods = {}};
                for (const auto& m : tdecl->methods) {
                    rtype.methods[m.name] = &m;
                }
                types_[tdecl->name] = std::move(rtype);
            } else if (const auto* fn = std::get_if<FuncDeclStmt>(&stmt->node)) {
                functions_[fn->name] = UserFunction{.decl = fn, .closure = globals_};
            }
        }

        // Second pass: run top-level statements.
        for (const auto& stmt : program.statements) {
            if (std::holds_alternative<FuncDeclStmt>(stmt->node) ||
                std::holds_alternative<TypeDeclStmt>(stmt->node)) {
                continue;
            }
            if (const auto* expr_stmt = std::get_if<ExprStmt>(&stmt->node)) {
                last_value = eval_expr(*expr_stmt->expr, globals_);
            } else {
                eval_stmt(*stmt, globals_);
                last_value = Value{};
            }
        }

        // If `func main()` exists and auto-invoke is enabled, run it now.
        if (invoke_main) {
            if (auto it = functions_.find("main"); it != functions_.end()) {
                last_value = call_function("main", {}, SourceSpan{0, 0});
            }
        }

        return last_value;
    } catch (const RuntimeErrorSignal& err) {
        return std::unexpected(err.what());
    } catch (const FailureSignal& fail) {
        diagnostics.error(fail.span, "unhandled `<decides>` failure");
        return std::unexpected("unhandled failure");
    } catch (const ReturnSignal& ret) {
        diagnostics.error(ret.span, "`return` can only be used inside a function");
        return std::unexpected("`return` outside of function");
    } catch (const BreakSignal& brk) {
        diagnostics.error(brk.span, "`break` can only be used inside a loop");
        return std::unexpected("`break` outside of loop");
    } catch (const ContinueSignal& cont) {
        diagnostics.error(cont.span, "`continue` can only be used inside a loop");
        return std::unexpected("`continue` outside of loop");
    }
}

Value Evaluator::eval_block(const BlockExpr& block, std::shared_ptr<Environment> env) {
    auto block_env = std::make_shared<Environment>(std::move(env));
    for (const auto& stmt : block.statements) {
        eval_stmt(*stmt, block_env);
    }
    if (block.tail_expr) {
        return eval_expr(*block.tail_expr, block_env);
    }
    return Value{};
}

void Evaluator::eval_stmt(const Stmt& stmt, std::shared_ptr<Environment> env) {
    std::visit(
        Overloaded{
            [&](const ImportStmt&) {},
            [&](const InterfaceDeclStmt&) {},
            [&](const EnumDeclStmt&) {},
            [&](const ForStmt&) {
                runtime_error(stmt.span, "`for` loops require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const VarDeclStmt& s) {
                Value init = eval_expr(*s.initializer, env);
                if (s.type) {
                    init = coerce_if_needed(init, s.type->name);
                }
                env->define(s.name, std::move(init), s.is_mutable);
            },
            [&](const FuncDeclStmt& s) {
                functions_[s.name] = UserFunction{.decl = &s, .closure = env};
            },
            [&](const TypeDeclStmt& s) {
                RuntimeTypeDef rtype{.decl = &s, .methods = {}};
                for (const auto& m : s.methods) {
                    rtype.methods[m.name] = &m;
                }
                types_[s.name] = std::move(rtype);
            },
            [&](const ReturnStmt& s) {
                Value val = s.value ? eval_expr(*s.value, env) : Value{};
                throw ReturnSignal{.value = std::move(val), .span = stmt.span};
            },
            [&](const WhileStmt& s) {
                while (true) {
                    Value cond = eval_expr(*s.condition, env);
                    if (!cond.is_bool()) {
                        runtime_error(
                            s.condition->span,
                            std::format("`while` condition must be `bool`, got `{}`", cond.type_name())
                        );
                    }
                    if (!std::get<bool>(cond.data)) {
                        break;
                    }
                    try {
                        (void)eval_block(s.body, env);
                    } catch (const BreakSignal&) {
                        break;
                    } catch (const ContinueSignal&) {
                        continue;
                    }
                }
            },
            [&](const LoopStmt& s) {
                while (true) {
                    try {
                        (void)eval_block(s.body, env);
                    } catch (const BreakSignal&) {
                        break;
                    } catch (const ContinueSignal&) {
                        continue;
                    }
                }
            },
            [&](const BreakStmt&) {
                throw BreakSignal{.span = stmt.span};
            },
            [&](const ContinueStmt&) {
                throw ContinueSignal{.span = stmt.span};
            },
            [&](const DeferStmt& s) {
                (void)eval_block(s.body, env);
            },
            [&](const ExprStmt& s) {
                (void)eval_expr(*s.expr, env);
            },
        },
        stmt.node
    );
}

Value* Evaluator::resolve_lvalue_slot(const Expr& target, std::shared_ptr<Environment> env, SourceSpan assign_span) {
    if (const auto* ident = std::get_if<IdentifierExpr>(&target.node)) {
        auto* slot = env->lookup(ident->name);
        if (!slot) {
            runtime_error(target.span, std::format("cannot assign to undefined variable `{}`", ident->name));
        }
        if (!slot->is_mutable) {
            runtime_error(
                assign_span,
                std::format("cannot assign to immutable variable `{}`", ident->name),
                std::format("declare `{}` with `var` instead of `let` if it needs to change", ident->name)
            );
        }
        return &slot->value;
    }

    if (const auto* mem = std::get_if<MemberExpr>(&target.node)) {
        // Handle `self.field = ...` inside class methods
        if (std::holds_alternative<SelfExpr>(mem->object->node)) {
            auto* self_slot = env->lookup("self");
            if (!self_slot) {
                runtime_error(mem->object->span, "`self` is not defined in this scope");
            }
            if (self_slot->value.is_class()) {
                auto& inst = std::get<std::shared_ptr<ClassInstance>>(self_slot->value.data);
                auto fit = inst->fields.find(mem->member);
                if (fit == inst->fields.end()) {
                    runtime_error(target.span, std::format("`{}` has no field `{}`", inst->type_name, mem->member));
                }
                return &fit->second;
            }
            runtime_error(assign_span, "cannot mutate field on immutable value-type `self`");
        }

        // Handle `obj.field = ...` where `obj` is a variable holding a class or mutable struct
        if (const auto* owner_ident = std::get_if<IdentifierExpr>(&mem->object->node)) {
            auto* slot = env->lookup(owner_ident->name);
            if (!slot) {
                runtime_error(mem->object->span, std::format("undefined variable `{}`", owner_ident->name));
            }
            if (slot->value.is_class()) {
                auto& inst = std::get<std::shared_ptr<ClassInstance>>(slot->value.data);
                auto fit = inst->fields.find(mem->member);
                if (fit == inst->fields.end()) {
                    runtime_error(target.span, std::format("`{}` has no field `{}`", inst->type_name, mem->member));
                }
                return &fit->second;
            }
            if (slot->value.is_struct()) {
                if (!slot->is_mutable) {
                    runtime_error(
                        assign_span,
                        std::format("cannot mutate field `{}` of immutable struct `{}`", mem->member, owner_ident->name),
                        std::format("declare `{}` with `var` instead of `let`", owner_ident->name)
                    );
                }
                auto& inst = std::get<StructBox>(slot->value.data);
                auto fit = inst->fields.find(mem->member);
                if (fit == inst->fields.end()) {
                    runtime_error(target.span, std::format("`{}` has no field `{}`", inst->type_name, mem->member));
                }
                return &fit->second;
            }
            runtime_error(target.span, std::format("type `{}` has no mutable fields", slot->value.type_name()));
        }

        // Chained class member access: `a.b.field = ...`
        Value owner = eval_expr(*mem->object, env);
        if (owner.is_class()) {
            auto& inst = std::get<std::shared_ptr<ClassInstance>>(owner.data);
            auto fit = inst->fields.find(mem->member);
            if (fit == inst->fields.end()) {
                runtime_error(target.span, std::format("`{}` has no field `{}`", inst->type_name, mem->member));
            }
            return &fit->second;
        }
        runtime_error(assign_span, "cannot mutate field on temporary value");
    }

    runtime_error(assign_span, "invalid assignment target");
}

Value Evaluator::eval_expr(const Expr& expr, std::shared_ptr<Environment> env) {
    return std::visit(
        Overloaded{
            [&](const IntLiteralExpr& e) -> Value { return Value{e.value}; },
            [&](const FloatLiteralExpr& e) -> Value { return Value{e.value}; },
            [&](const BoolLiteralExpr& e) -> Value { return Value{e.value}; },
            [&](const NoneLiteralExpr&) -> Value { return Value{}; },
            [&](const StringLiteralExpr& e) -> Value { return Value{e.value}; },
            [&](const IdentifierExpr& e) -> Value {
                if (auto* slot = env->lookup(e.name)) {
                    return slot->value;
                }
                runtime_error(expr.span, std::format("undefined variable `{}`", e.name));
            },
            [&](const SelfExpr&) -> Value {
                if (auto* slot = env->lookup("self")) {
                    return slot->value;
                }
                runtime_error(expr.span, "`self` can only be used inside a method");
            },
            [&](const MemberExpr& e) -> Value {
                Value obj = eval_expr(*e.object, env);
                if (obj.is_struct()) {
                    const auto& inst = std::get<StructBox>(obj.data);
                    auto fit = inst->fields.find(e.member);
                    if (fit == inst->fields.end()) {
                        runtime_error(expr.span, std::format("`{}` has no field `{}`", inst->type_name, e.member));
                    }
                    return fit->second;
                }
                if (obj.is_class()) {
                    const auto& inst = std::get<std::shared_ptr<ClassInstance>>(obj.data);
                    auto fit = inst->fields.find(e.member);
                    if (fit == inst->fields.end()) {
                        runtime_error(expr.span, std::format("`{}` has no field `{}`", inst->type_name, e.member));
                    }
                    return fit->second;
                }
                runtime_error(expr.span, std::format("type `{}` has no member `{}`", obj.type_name(), e.member));
            },
            [&](const SafeMemberExpr& e) -> Value {
                Value obj = eval_expr(*e.object, env);
                if (obj.is_void()) return Value{};
                if (obj.is_struct()) {
                    const auto& inst = std::get<StructBox>(obj.data);
                    if (auto fit = inst->fields.find(e.member); fit != inst->fields.end()) return fit->second;
                }
                if (obj.is_class()) {
                    const auto& inst = std::get<std::shared_ptr<ClassInstance>>(obj.data);
                    if (auto fit = inst->fields.find(e.member); fit != inst->fields.end()) return fit->second;
                }
                runtime_error(expr.span, std::format("type `{}` has no member `{}`", obj.type_name(), e.member));
            },
            [&](const CoalesceExpr& e) -> Value {
                try {
                    Value lhs = eval_expr(*e.left, env);
                    if (!lhs.is_void()) return lhs;
                } catch (const FailureSignal&) {
                }
                return eval_expr(*e.right, env);
            },
            [&](const UnaryExpr& e) -> Value {
                Value operand = eval_expr(*e.operand, env);
                if (e.op == TokenKind::Minus) {
                    if (operand.is_int()) {
                        return Value{-std::get<std::int64_t>(operand.data)};
                    }
                    if (operand.is_float()) {
                        return Value{-std::get<double>(operand.data)};
                    }
                    runtime_error(expr.span, std::format("cannot negate value of type `{}`", operand.type_name()));
                }
                if (e.op == TokenKind::Bang) {
                    if (operand.is_bool()) {
                        return Value{!std::get<bool>(operand.data)};
                    }
                    runtime_error(expr.span, std::format("logical `!` requires `bool`, got `{}`", operand.type_name()));
                }
                runtime_error(expr.span, "unsupported unary operator");
            },
            [&](const TryExpr& e) -> Value {
                Value val = eval_expr(*e.operand, env);
                // If operand was a bool guard `(cond)?`, fail when false!
                // If operand was a `<decides>` call, FailureSignal already propagated out of eval_expr.
                if (val.is_bool() && !std::holds_alternative<CallExpr>(e.operand->node)) {
                    if (!std::get<bool>(val.data)) {
                        throw FailureSignal{.span = expr.span};
                    }
                }
                return val;
            },
            [&](const BinaryExpr& e) -> Value {
                if (e.op == TokenKind::AmpAmp) {
                    Value lhs = eval_expr(*e.left, env);
                    if (!lhs.is_bool()) {
                        runtime_error(e.left->span, std::format("`&&` requires `bool`, got `{}`", lhs.type_name()));
                    }
                    if (!std::get<bool>(lhs.data)) {
                        return Value{false};
                    }
                    Value rhs = eval_expr(*e.right, env);
                    if (!rhs.is_bool()) {
                        runtime_error(e.right->span, std::format("`&&` requires `bool`, got `{}`", rhs.type_name()));
                    }
                    return rhs;
                }
                if (e.op == TokenKind::PipePipe) {
                    Value lhs = eval_expr(*e.left, env);
                    if (!lhs.is_bool()) {
                        runtime_error(e.left->span, std::format("`||` requires `bool`, got `{}`", lhs.type_name()));
                    }
                    if (std::get<bool>(lhs.data)) {
                        return Value{true};
                    }
                    Value rhs = eval_expr(*e.right, env);
                    if (!rhs.is_bool()) {
                        runtime_error(e.right->span, std::format("`||` requires `bool`, got `{}`", rhs.type_name()));
                    }
                    return rhs;
                }

                Value lhs = eval_expr(*e.left, env);
                Value rhs = eval_expr(*e.right, env);

                if (e.op == TokenKind::EqualEqual) {
                    return Value{values_equal(lhs, rhs)};
                }
                if (e.op == TokenKind::BangEqual) {
                    return Value{!values_equal(lhs, rhs)};
                }

                if (e.op == TokenKind::Plus && lhs.is_string() && rhs.is_string()) {
                    return Value{std::get<std::string>(lhs.data) + std::get<std::string>(rhs.data)};
                }

                if (lhs.is_number() && rhs.is_number()) {
                    const bool both_int = lhs.is_int() && rhs.is_int();
                    switch (e.op) {
                        case TokenKind::Plus:
                            return both_int
                                ? Value{std::get<std::int64_t>(lhs.data) + std::get<std::int64_t>(rhs.data)}
                                : Value{lhs.as_double() + rhs.as_double()};
                        case TokenKind::Minus:
                            return both_int
                                ? Value{std::get<std::int64_t>(lhs.data) - std::get<std::int64_t>(rhs.data)}
                                : Value{lhs.as_double() - rhs.as_double()};
                        case TokenKind::Star:
                            return both_int
                                ? Value{std::get<std::int64_t>(lhs.data) * std::get<std::int64_t>(rhs.data)}
                                : Value{lhs.as_double() * rhs.as_double()};
                        case TokenKind::Slash:
                            if (both_int) {
                                const auto denom = std::get<std::int64_t>(rhs.data);
                                if (denom == 0) runtime_error(e.right->span, "division by zero");
                                return Value{std::get<std::int64_t>(lhs.data) / denom};
                            } else {
                                const double denom = rhs.as_double();
                                if (denom == 0.0) runtime_error(e.right->span, "division by zero");
                                return Value{lhs.as_double() / denom};
                            }
                        case TokenKind::Percent:
                            if (both_int) {
                                const auto denom = std::get<std::int64_t>(rhs.data);
                                if (denom == 0) runtime_error(e.right->span, "modulo by zero");
                                return Value{std::get<std::int64_t>(lhs.data) % denom};
                            } else {
                                const double denom = rhs.as_double();
                                if (denom == 0.0) runtime_error(e.right->span, "modulo by zero");
                                return Value{std::fmod(lhs.as_double(), denom)};
                            }
                        case TokenKind::Less:
                            return Value{lhs.as_double() < rhs.as_double()};
                        case TokenKind::LessEqual:
                            return Value{lhs.as_double() <= rhs.as_double()};
                        case TokenKind::Greater:
                            return Value{lhs.as_double() > rhs.as_double()};
                        case TokenKind::GreaterEqual:
                            return Value{lhs.as_double() >= rhs.as_double()};
                        default:
                            break;
                    }
                }

                std::string hint;
                if (e.op == TokenKind::Plus && (lhs.is_string() || rhs.is_string())) {
                    hint = "use `str(...)` to convert numbers or booleans before concatenating with a string";
                }
                runtime_error(
                    expr.span,
                    std::format(
                        "operator `{}` is not supported for `{}` and `{}`",
                        token_kind_name(e.op), lhs.type_name(), rhs.type_name()
                    ),
                    std::move(hint)
                );
            },
            [&](const AssignExpr& e) -> Value {
                Value* slot_val = resolve_lvalue_slot(*e.target, env, expr.span);
                Value rhs = eval_expr(*e.value, env);

                if (e.op == TokenKind::Equal) {
                    if (slot_val->is_float() && rhs.is_int()) {
                        *slot_val = Value{rhs.as_double()};
                    } else {
                        *slot_val = rhs;
                    }
                    return *slot_val;
                }

                Value& cur = *slot_val;
                if (e.op == TokenKind::PlusEqual && cur.is_string() && rhs.is_string()) {
                    std::get<std::string>(cur.data) += std::get<std::string>(rhs.data);
                    return cur;
                }
                if (cur.is_number() && rhs.is_number()) {
                    const bool both_int = cur.is_int() && rhs.is_int();
                    switch (e.op) {
                        case TokenKind::PlusEqual:
                            cur = both_int
                                ? Value{std::get<std::int64_t>(cur.data) + std::get<std::int64_t>(rhs.data)}
                                : Value{cur.as_double() + rhs.as_double()};
                            return cur;
                        case TokenKind::MinusEqual:
                            cur = both_int
                                ? Value{std::get<std::int64_t>(cur.data) - std::get<std::int64_t>(rhs.data)}
                                : Value{cur.as_double() - rhs.as_double()};
                            return cur;
                        case TokenKind::StarEqual:
                            cur = both_int
                                ? Value{std::get<std::int64_t>(cur.data) * std::get<std::int64_t>(rhs.data)}
                                : Value{cur.as_double() * rhs.as_double()};
                            return cur;
                        case TokenKind::SlashEqual:
                            if (both_int) {
                                const auto d = std::get<std::int64_t>(rhs.data);
                                if (d == 0) runtime_error(e.value->span, "division by zero");
                                cur = Value{std::get<std::int64_t>(cur.data) / d};
                            } else {
                                const double d = rhs.as_double();
                                if (d == 0.0) runtime_error(e.value->span, "division by zero");
                                cur = Value{cur.as_double() / d};
                            }
                            return cur;
                        default:
                            break;
                    }
                }

                runtime_error(
                    expr.span,
                    std::format("invalid compound assignment between `{}` and `{}`", cur.type_name(), rhs.type_name())
                );
            },
            [&](const CallExpr& e) -> Value {
                // Method call: `obj.method(args...)`
                if (const auto* mem = std::get_if<MemberExpr>(&e.callee->node)) {
                    Value receiver = eval_expr(*mem->object, env);
                    std::vector<Value> args;
                    args.reserve(e.args.size());
                    for (const auto& arg : e.args) {
                        args.push_back(eval_expr(*arg, env));
                    }
                    return call_method(std::move(receiver), mem->member, args, expr.span);
                }

                const auto* ident = std::get_if<IdentifierExpr>(&e.callee->node);
                if (!ident) {
                    runtime_error(e.callee->span, "callee must be a function, method, or type name");
                }
                std::vector<Value> args;
                args.reserve(e.args.size());
                for (const auto& arg : e.args) {
                    args.push_back(eval_expr(*arg, env));
                }
                return call_function(ident->name, args, expr.span);
            },
            [&](const BlockExpr& e) -> Value {
                return eval_block(e, env);
            },
            [&](const IfExpr& e) -> Value {
                Value cond = eval_expr(*e.condition, env);
                if (!cond.is_bool()) {
                    runtime_error(
                        e.condition->span,
                        std::format("`if` condition must be `bool`, got `{}`", cond.type_name())
                    );
                }
                if (std::get<bool>(cond.data)) {
                    return eval_block(e.then_branch, env);
                }
                if (e.else_branch) {
                    return eval_expr(**e.else_branch, env);
                }
                return Value{};
            },
            [&](const IfLetExpr& e) -> Value {
                try {
                    Value bound = eval_expr(*e.failable_expr, env);
                    auto then_env = std::make_shared<Environment>(env);
                    then_env->define(e.binding_name, std::move(bound), false);
                    return eval_block(e.then_branch, then_env);
                } catch (const FailureSignal&) {
                    if (e.else_branch) {
                        return eval_expr(**e.else_branch, env);
                    }
                    return Value{};
                }
            },
            [&](const AwaitExpr&) -> Value {
                runtime_error(expr.span, "`await` requires the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const SpawnExpr&) -> Value {
                runtime_error(expr.span, "`spawn` requires the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const ConcurrencyExpr&) -> Value {
                runtime_error(expr.span, "`race`/`sync` require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const ListLiteralExpr&) -> Value {
                runtime_error(expr.span, "lists require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const RangeExpr&) -> Value {
                runtime_error(expr.span, "ranges require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const IndexExpr&) -> Value {
                runtime_error(expr.span, "indexing requires the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const EnumVariantExpr&) -> Value {
                runtime_error(expr.span, "enums require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const MatchExpr&) -> Value {
                runtime_error(expr.span, "`match` requires the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const InterpolatedStringExpr&) -> Value {
                runtime_error(expr.span, "interpolated strings require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const MapLiteralExpr&) -> Value {
                runtime_error(expr.span, "maps require the NoxLang Bytecode VM (`noxlang run`)");
            },
            [&](const LambdaExpr&) -> Value {
                runtime_error(expr.span, "lambdas require the NoxLang Bytecode VM (`noxlang run`)");
            },
        },
        expr.node
    );
}

Value Evaluator::construct_type(const RuntimeTypeDef& rtype, const std::vector<Value>& args, SourceSpan call_span) {
    const TypeDeclStmt& decl = *rtype.decl;
    if (args.size() > decl.fields.size()) {
        runtime_error(
            call_span,
            std::format("`{}` expects at most {} argument(s), got {}", decl.name, decl.fields.size(), args.size())
        );
    }

    std::vector<std::string> order;
    std::unordered_map<std::string, Value> field_values;
    order.reserve(decl.fields.size());

    for (std::size_t i = 0; i < decl.fields.size(); ++i) {
        const FieldDecl& f = decl.fields[i];
        order.push_back(f.name);
        if (i < args.size()) {
            field_values[f.name] = coerce_if_needed(args[i], f.type.name);
        } else if (f.default_value) {
            field_values[f.name] = coerce_if_needed(eval_expr(*f.default_value, globals_), f.type.name);
        } else {
            runtime_error(call_span, std::format("missing required argument for field `{}.{}`", decl.name, f.name));
        }
    }

    if (decl.kind == TypeDeclKind::Struct) {
        return Value{StructBox(StructInstance{
            .type_name = decl.name,
            .field_order = std::move(order),
            .fields = std::move(field_values),
        })};
    }

    return Value{std::make_shared<ClassInstance>(ClassInstance{
        .type_name = decl.name,
        .field_order = std::move(order),
        .fields = std::move(field_values),
    })};
}

Value Evaluator::invoke_func_decl(
    const FuncDeclStmt& decl,
    std::shared_ptr<Environment> closure,
    const Value* self_val,
    const std::vector<Value>& args,
    SourceSpan call_span
) {
    if (args.size() != decl.params.size()) {
        runtime_error(
            call_span,
            std::format(
                "function `{}` expects {} argument(s), got {}",
                decl.name, decl.params.size(), args.size()
            )
        );
    }

    if (call_depth_ >= kMaxCallDepth) {
        runtime_error(call_span, std::format("maximum recursion depth ({}) exceeded", kMaxCallDepth));
    }

    auto call_env = std::make_shared<Environment>(std::move(closure));
    if (self_val) {
        call_env->define("self", *self_val, false);
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        Value coerced = decl.params[i].type
            ? coerce_if_needed(args[i], decl.params[i].type->name)
            : args[i];
        call_env->define(decl.params[i].name, std::move(coerced), false);
    }

    ++call_depth_;
    struct DepthGuard {
        int& depth;
        ~DepthGuard() { --depth; }
    } guard{call_depth_};

    try {
        Value ret = eval_block(decl.body, call_env);
        if (decl.return_type) {
            ret = coerce_if_needed(ret, decl.return_type->name);
        }
        return ret;
    } catch (const ReturnSignal& ret) {
        if (decl.return_type) {
            return coerce_if_needed(ret.value, decl.return_type->name);
        }
        return ret.value;
    }
}

Value Evaluator::call_method(
    Value receiver,
    const std::string& method_name,
    const std::vector<Value>& args,
    SourceSpan call_span
) {
    const std::string tname(receiver.type_name());
    auto tit = types_.find(tname);
    if (tit == types_.end()) {
        runtime_error(call_span, std::format("type `{}` has no method `{}`", tname, method_name));
    }
    auto mit = tit->second.methods.find(method_name);
    if (mit == tit->second.methods.end()) {
        runtime_error(call_span, std::format("type `{}` has no method `{}`", tname, method_name));
    }
    return invoke_func_decl(*mit->second, globals_, &receiver, args, call_span);
}

Value Evaluator::call_function(const std::string& name, const std::vector<Value>& args, SourceSpan call_span) {
    // Built-in functions
    if (name == "print") {
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i > 0) out_ << ' ';
            out_ << args[i].to_string();
        }
        out_ << '\n';
        return Value{};
    }

    if (name == "str") {
        if (args.size() != 1) {
            runtime_error(call_span, std::format("`str` expects 1 argument, got {}", args.size()));
        }
        return Value{args[0].to_string()};
    }

    if (name == "int") {
        if (args.size() != 1) {
            runtime_error(call_span, std::format("`int` expects 1 argument, got {}", args.size()));
        }
        if (args[0].is_int()) return args[0];
        if (args[0].is_float()) return Value{static_cast<std::int64_t>(std::get<double>(args[0].data))};
        if (args[0].is_bool()) return Value{static_cast<std::int64_t>(std::get<bool>(args[0].data) ? 1 : 0)};
        runtime_error(call_span, std::format("cannot convert `{}` to `int`", args[0].type_name()));
    }

    if (name == "float") {
        if (args.size() != 1) {
            runtime_error(call_span, std::format("`float` expects 1 argument, got {}", args.size()));
        }
        if (args[0].is_number()) return Value{args[0].as_double()};
        runtime_error(call_span, std::format("cannot convert `{}` to `float`", args[0].type_name()));
    }

    if (name == "len") {
        if (args.size() != 1 || !args[0].is_string()) {
            runtime_error(call_span, "`len` expects 1 `string` argument");
        }
        return Value{static_cast<std::int64_t>(std::get<std::string>(args[0].data).size())};
    }

    if (name == "clock_ms") {
        if (!args.empty()) {
            runtime_error(call_span, "`clock_ms` expects 0 arguments");
        }
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return Value{std::chrono::duration<double, std::milli>(now).count()};
    }

    if (name == "abs") {
        if (args.size() != 1 || !args[0].is_number()) {
            runtime_error(call_span, "`abs` expects 1 numeric argument");
        }
        if (args[0].is_int()) {
            return Value{std::abs(std::get<std::int64_t>(args[0].data))};
        }
        return Value{std::abs(std::get<double>(args[0].data))};
    }

    if (name == "min" || name == "max") {
        if (args.size() != 2 || !args[0].is_number() || !args[1].is_number()) {
            runtime_error(call_span, std::format("`{}` expects 2 numeric arguments", name));
        }
        const bool want_min = (name == "min");
        if (args[0].is_int() && args[1].is_int()) {
            const auto a = std::get<std::int64_t>(args[0].data);
            const auto b = std::get<std::int64_t>(args[1].data);
            return Value{want_min ? std::min(a, b) : std::max(a, b)};
        }
        const double a = args[0].as_double();
        const double b = args[1].as_double();
        return Value{want_min ? std::min(a, b) : std::max(a, b)};
    }

    // Type constructor call (`Vec3(...)`, `Player()`)
    if (auto tit = types_.find(name); tit != types_.end()) {
        return construct_type(tit->second, args, call_span);
    }

    // User-defined function
    auto it = functions_.find(name);
    if (it == functions_.end()) {
        runtime_error(call_span, std::format("undefined function or type `{}`", name));
    }

    return invoke_func_decl(*it->second.decl, it->second.closure, nullptr, args, call_span);
}

} // namespace nox
