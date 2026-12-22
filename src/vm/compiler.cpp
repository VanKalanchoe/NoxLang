#include "nox/compiler.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

std::optional<BuiltinId> lookup_builtin(std::string_view name) noexcept {
    if (name == "print") return BuiltinId::Print;
    if (name == "str") return BuiltinId::Str;
    if (name == "int") return BuiltinId::Int;
    if (name == "float") return BuiltinId::Float;
    if (name == "len") return BuiltinId::Len;
    if (name == "abs") return BuiltinId::Abs;
    if (name == "min") return BuiltinId::Min;
    if (name == "max") return BuiltinId::Max;
    if (name == "sqrt") return BuiltinId::Sqrt;
    if (name == "sin") return BuiltinId::Sin;
    if (name == "cos") return BuiltinId::Cos;
    if (name == "tan") return BuiltinId::Tan;
    if (name == "floor") return BuiltinId::Floor;
    if (name == "ceil") return BuiltinId::Ceil;
    if (name == "round") return BuiltinId::Round;
    if (name == "pow") return BuiltinId::Pow;
    if (name == "clamp") return BuiltinId::Clamp;
    if (name == "lerp") return BuiltinId::Lerp;
    if (name == "clock_ms") return BuiltinId::ClockMs;
    if (name == "asin") return BuiltinId::Asin;
    if (name == "acos") return BuiltinId::Acos;
    if (name == "atan2") return BuiltinId::Atan2;
    if (name == "sign") return BuiltinId::Sign;
    if (name == "move_toward") return BuiltinId::MoveToward;
    if (name == "smoothstep") return BuiltinId::Smoothstep;
    if (name == "deg_to_rad") return BuiltinId::DegToRad;
    if (name == "rad_to_deg") return BuiltinId::RadToDeg;
    if (name == "rand_float") return BuiltinId::RandFloat;
    if (name == "rand_int") return BuiltinId::RandInt;
    if (name == "to_json") return BuiltinId::ToJson;
    if (name == "seed_rand") return BuiltinId::SeedRand;
    return std::nullopt;
}

bool has_effect(const std::vector<std::string>& effects, std::string_view name) {
    return std::any_of(effects.begin(), effects.end(), [&](const std::string& e) { return e == name; });
}

struct LoopContext {
    std::optional<std::uint16_t> continue_ip;
    std::vector<std::size_t> continue_jumps;
    std::vector<std::size_t> break_jumps;
    std::size_t body_scope_depth = 0;
};

using EnumTagMap = std::unordered_map<std::string, std::unordered_map<std::string, std::uint16_t>>;

struct CaptureSpec {
    std::string name;
    std::uint16_t parent_slot = 0;
};

/// Compiles a single function, method, field initializer, concurrency branch, or top-level chunk.
class FunctionCompiler {
public:
    FunctionCompiler(
        std::string name,
        bool is_top_level,
        bool is_method,
        const std::unordered_set<std::string>& known_types,
        const std::unordered_set<std::string>& known_functions,
        const EnumTagMap& known_enums,
        CompiledModule& module_out,
        std::size_t& synthetic_counter,
        DiagnosticEngine& diagnostics
    )
        : is_top_level_(is_top_level),
          is_method_(is_method),
          known_types_(known_types),
          known_functions_(known_functions),
          known_enums_(known_enums),
          module_out_(module_out),
          synthetic_counter_(synthetic_counter),
          diagnostics_(diagnostics) {
        fn_.name = std::move(name);
        fn_.is_method = is_method;
        if (!is_top_level_) {
            push_scope();
            if (is_method_) {
                (void)declare_local("self");
            }
        }
    }

    CompiledFunction compile_func(const FuncDeclStmt& decl) {
        fn_.transacts = has_effect(decl.effects, "transacts");
        fn_.decides = has_effect(decl.effects, "decides") || fn_.transacts;
        fn_.suspends = has_effect(decl.effects, "suspends");
        fn_.return_type = decl.return_type ? decl.return_type->name : "void";
        fn_.param_defaults.resize(decl.params.size());
        for (std::size_t i = 0; i < decl.params.size(); ++i) {
            const auto& p = decl.params[i];
            fn_.param_names.push_back(p.name);
            fn_.param_types.push_back(p.type ? p.type->name : "");
            if (p.default_value) {
                FunctionCompiler def_fc(
                    std::format("{}_default_{}", fn_.name, p.name),
                    false,
                    false,
                    known_types_,
                    known_functions_,
                    known_enums_,
                    module_out_,
                    synthetic_counter_,
                    diagnostics_
                );
                fn_.param_defaults[i] = std::make_shared<CompiledFunction>(
                    def_fc.compile_single_expr(*p.default_value, p.type ? p.type->name : "")
                );
            }
            (void)declare_local(p.name);
        }

        compile_block(decl.body, /*produce_value=*/true);
        if (fn_.return_type == "float") {
            chunk().emit_op(OpCode::CoerceFloat, decl.span);
        }
        chunk().emit_op(OpCode::Return, decl.span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_single_expr(const Expr& expr, const std::string& target_type) {
        fn_.return_type = target_type;
        compile_expr(expr);
        if (target_type == "float") {
            chunk().emit_op(OpCode::CoerceFloat, expr.span);
        }
        chunk().emit_op(OpCode::Return, expr.span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_captured_expr(const Expr& expr, const std::vector<CaptureSpec>& captures) {
        fn_.suspends = true;
        fn_.return_type = "void";
        for (const auto& cap : captures) {
            fn_.param_names.push_back(cap.name);
            fn_.param_types.emplace_back("");
            (void)declare_local(cap.name);
        }
        compile_expr(expr);
        chunk().emit_op(OpCode::Pop, expr.span);
        chunk().emit_op(OpCode::Void, expr.span);
        chunk().emit_op(OpCode::Return, expr.span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_captured_stmt(const Stmt& stmt, const std::vector<CaptureSpec>& captures) {
        fn_.suspends = true;
        fn_.return_type = "void";
        for (const auto& cap : captures) {
            fn_.param_names.push_back(cap.name);
            fn_.param_types.emplace_back("");
            (void)declare_local(cap.name);
        }
        compile_stmt(stmt);
        chunk().emit_op(OpCode::Void, stmt.span);
        chunk().emit_op(OpCode::Return, stmt.span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_captured_block(const BlockExpr& block, const std::vector<CaptureSpec>& captures, SourceSpan span) {
        fn_.return_type = "void";
        for (const auto& cap : captures) {
            fn_.param_names.push_back(cap.name);
            fn_.param_types.emplace_back("");
            (void)declare_local(cap.name);
        }
        compile_block(block, /*produce_value=*/false);
        chunk().emit_op(OpCode::Void, span);
        chunk().emit_op(OpCode::Return, span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_lambda(const LambdaExpr& lam, const std::vector<CaptureSpec>& captures, SourceSpan span) {
        fn_.capture_count = static_cast<std::uint16_t>(captures.size());
        fn_.return_type = lam.return_type ? lam.return_type->name : "";
        for (const auto& cap : captures) {
            fn_.param_names.push_back(cap.name);
            fn_.param_types.emplace_back("");
            (void)declare_local(cap.name);
        }
        for (const auto& p : lam.params) {
            fn_.param_names.push_back(p.name);
            fn_.param_types.push_back(p.type ? p.type->name : "");
            (void)declare_local(p.name);
        }
        compile_expr(*lam.body);
        if (fn_.return_type == "float") {
            chunk().emit_op(OpCode::CoerceFloat, span);
        }
        chunk().emit_op(OpCode::Return, span);
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

    CompiledFunction compile_top_level(const Program& program) {
        const Stmt* last_exec_stmt = nullptr;
        for (const auto& stmt : program.statements) {
            if (!std::holds_alternative<FuncDeclStmt>(stmt->node) &&
                !std::holds_alternative<TypeDeclStmt>(stmt->node) &&
                !std::holds_alternative<InterfaceDeclStmt>(stmt->node) &&
                !std::holds_alternative<EnumDeclStmt>(stmt->node) &&
                !std::holds_alternative<ImportStmt>(stmt->node)) {
                last_exec_stmt = stmt.get();
            }
        }

        bool left_value = false;
        for (const auto& stmt : program.statements) {
            if (std::holds_alternative<FuncDeclStmt>(stmt->node) ||
                std::holds_alternative<TypeDeclStmt>(stmt->node) ||
                std::holds_alternative<InterfaceDeclStmt>(stmt->node) ||
                std::holds_alternative<EnumDeclStmt>(stmt->node) ||
                std::holds_alternative<ImportStmt>(stmt->node)) {
                continue;
            }
            if (stmt.get() == last_exec_stmt) {
                if (const auto* es = std::get_if<ExprStmt>(&stmt->node)) {
                    compile_expr(*es->expr);
                    left_value = true;
                    continue;
                }
            }
            compile_stmt(*stmt);
        }

        if (!left_value) {
            chunk().emit_op(OpCode::Void, SourceSpan{});
        }
        chunk().emit_op(OpCode::Return, SourceSpan{});
        fn_.local_count = next_local_slot_;
        return std::move(fn_);
    }

private:
    BytecodeChunk& chunk() noexcept { return fn_.chunk; }

    void push_scope() {
        scopes_.emplace_back();
        scope_has_defer_.push_back(false);
    }

    void pop_scope() {
        if (!scopes_.empty()) {
            scopes_.pop_back();
        }
        if (!scope_has_defer_.empty()) {
            scope_has_defer_.pop_back();
        }
    }

    void emit_scope_defers_and_pop(SourceSpan span) {
        if (!scope_has_defer_.empty() && scope_has_defer_.back()) {
            chunk().emit_op(OpCode::RunDefers, span);
            chunk().emit_u8(static_cast<std::uint8_t>(scopes_.size()), span);
        }
        pop_scope();
    }

    bool any_defer_from_scope(std::size_t min_depth) const noexcept {
        for (std::size_t i = min_depth; i <= scope_has_defer_.size(); ++i) {
            if (i > 0 && scope_has_defer_[i - 1]) return true;
        }
        return false;
    }

    std::uint16_t declare_local(const std::string& name) {
        const std::uint16_t slot = next_local_slot_++;
        scopes_.back()[name] = slot;
        if (fn_.local_names.size() <= slot) {
            fn_.local_names.resize(static_cast<std::size_t>(slot) + 1);
        }
        fn_.local_names[slot] = name;
        return slot;
    }

    [[nodiscard]] std::optional<std::uint16_t> resolve_local(const std::string& name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (auto found = it->find(name); found != it->end()) {
                return found->second;
            }
        }
        return std::nullopt;
    }

    /// Snapshot all currently visible local variables (including `self`) in deterministic order.
    [[nodiscard]] std::vector<CaptureSpec> visible_locals() const {
        std::vector<CaptureSpec> caps;
        std::unordered_set<std::string> seen;
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            for (const auto& [name, slot] : *it) {
                if (seen.insert(name).second) {
                    caps.push_back(CaptureSpec{.name = name, .parent_slot = slot});
                }
            }
        }
        std::sort(caps.begin(), caps.end(), [](const CaptureSpec& a, const CaptureSpec& b) {
            return a.parent_slot < b.parent_slot;
        });
        return caps;
    }

    std::uint16_t add_string_const(const std::string& s) {
        return chunk().add_constant(ConstantValue{s});
    }

    void emit_get_local(std::uint16_t slot, SourceSpan span) {
        switch (slot) {
            case 0: chunk().emit_op(OpCode::GetLocal0, span); break;
            case 1: chunk().emit_op(OpCode::GetLocal1, span); break;
            case 2: chunk().emit_op(OpCode::GetLocal2, span); break;
            case 3: chunk().emit_op(OpCode::GetLocal3, span); break;
            default:
                if (slot <= 255) {
                    chunk().emit_op(OpCode::GetLocalByte, span);
                    chunk().emit_u8(static_cast<std::uint8_t>(slot), span);
                } else {
                    chunk().emit_op(OpCode::GetLocal, span);
                    chunk().emit_u16(slot, span);
                }
                break;
        }
    }

    void emit_set_local(std::uint16_t slot, SourceSpan span, bool pop_after) {
        if (slot <= 255) {
            chunk().emit_op(pop_after ? OpCode::SetLocalPopByte : OpCode::SetLocalByte, span);
            chunk().emit_u8(static_cast<std::uint8_t>(slot), span);
        } else {
            chunk().emit_op(OpCode::SetLocal, span);
            chunk().emit_u16(slot, span);
            if (pop_after) chunk().emit_op(OpCode::Pop, span);
        }
    }

    /// True if `expr` is guaranteed to yield a primitive, reference, or freshly-constructed value
    /// (so no `CloneIfStruct` runtime check/copy is needed!).
    bool needs_struct_clone(const Expr& expr) const {
        if (std::holds_alternative<IntLiteralExpr>(expr.node) ||
            std::holds_alternative<FloatLiteralExpr>(expr.node) ||
            std::holds_alternative<BoolLiteralExpr>(expr.node) ||
            std::holds_alternative<NoneLiteralExpr>(expr.node) ||
            std::holds_alternative<StringLiteralExpr>(expr.node) ||
            std::holds_alternative<InterpolatedStringExpr>(expr.node) ||
            std::holds_alternative<BinaryExpr>(expr.node) ||
            std::holds_alternative<UnaryExpr>(expr.node) ||
            std::holds_alternative<ListLiteralExpr>(expr.node) ||
            std::holds_alternative<MapLiteralExpr>(expr.node) ||
            std::holds_alternative<EnumVariantExpr>(expr.node)) {
            return false;
        }
        if (const auto* call = std::get_if<CallExpr>(&expr.node)) {
            if (const auto* id = std::get_if<IdentifierExpr>(&call->callee->node)) {
                if (known_types_.contains(id->name) || lookup_builtin(id->name).has_value()) {
                    return false;
                }
            }
        }
        return true;
    }

    void maybe_emit_clone(const Expr& expr) {
        if (needs_struct_clone(expr)) {
            chunk().emit_op(OpCode::CloneIfStruct, expr.span);
        }
    }

    /// Emits a fused `local < const` or `local <= const` conditional jump when possible;
    /// falls back to normal `compile_expr(cond)` + `JumpIfFalsePop`.
    std::size_t emit_cond_jump_false(const Expr& cond) {
        if (const auto* bin = std::get_if<BinaryExpr>(&cond.node)) {
            if (bin->op == TokenKind::Less || bin->op == TokenKind::LessEqual) {
                if (const auto* id = std::get_if<IdentifierExpr>(&bin->left->node)) {
                    if (auto slot = resolve_local(id->name); slot && *slot <= 255) {
                        std::optional<ConstantValue> cval;
                        if (const auto* iv = std::get_if<IntLiteralExpr>(&bin->right->node)) {
                            cval = ConstantValue{iv->value};
                        } else if (const auto* fv = std::get_if<FloatLiteralExpr>(&bin->right->node)) {
                            cval = ConstantValue{fv->value};
                        }
                        if (cval) {
                            const std::uint16_t cidx = chunk().add_constant(*cval);
                            const OpCode fused = (bin->op == TokenKind::Less)
                                ? OpCode::LessLocalConstJumpFalse
                                : OpCode::LessEqualLocalConstJumpFalse;
                            chunk().emit_op(fused, cond.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(*slot), cond.span);
                            chunk().emit_u16(cidx, cond.span);
                            const std::size_t off = chunk().code.size();
                            chunk().emit_u16(0xFFFF, cond.span);
                            return off;
                        }
                        if (bin->op == TokenKind::Less) {
                            if (const auto* rid = std::get_if<IdentifierExpr>(&bin->right->node)) {
                                if (auto rslot = resolve_local(rid->name); rslot && *rslot <= 255) {
                                    chunk().emit_op(OpCode::LessLocalLocalJumpFalse, cond.span);
                                    chunk().emit_u8(static_cast<std::uint8_t>(*slot), cond.span);
                                    chunk().emit_u8(static_cast<std::uint8_t>(*rslot), cond.span);
                                    const std::size_t off = chunk().code.size();
                                    chunk().emit_u16(0xFFFF, cond.span);
                                    return off;
                                }
                            }
                        }
                    }
                }
            }
        }
        compile_expr(cond);
        return chunk().emit_jump(OpCode::JumpIfFalsePop, cond.span);
    }

    void compile_block(const BlockExpr& block, bool produce_value) {
        push_scope();
        for (const auto& stmt : block.statements) {
            compile_stmt(*stmt);
        }
        if (produce_value) {
            if (block.tail_expr) {
                compile_expr(*block.tail_expr);
            } else {
                chunk().emit_op(OpCode::Void, SourceSpan{});
            }
        } else if (block.tail_expr) {
            if (const auto* asgn = std::get_if<AssignExpr>(&block.tail_expr->node)) {
                if (const auto* ident = std::get_if<IdentifierExpr>(&asgn->target->node)) {
                    if (auto slot = resolve_local(ident->name); slot && *slot <= 255) {
                        if (asgn->op == TokenKind::PlusEqual) {
                            if (const auto* iv = std::get_if<IntLiteralExpr>(&asgn->value->node); iv && iv->value == 1) {
                                chunk().emit_op(OpCode::IncLocalInt, block.tail_expr->span);
                                chunk().emit_u8(static_cast<std::uint8_t>(*slot), block.tail_expr->span);
                                emit_scope_defers_and_pop(block.tail_expr->span);
                                return;
                            }
                        } else if (asgn->op == TokenKind::Equal) {
                            if (const auto* bin = std::get_if<BinaryExpr>(&asgn->value->node);
                                bin && bin->op == TokenKind::Plus) {
                                const auto* lid = std::get_if<IdentifierExpr>(&bin->left->node);
                                const auto* riv = std::get_if<IntLiteralExpr>(&bin->right->node);
                                if (lid && lid->name == ident->name && riv && riv->value == 1) {
                                    chunk().emit_op(OpCode::IncLocalInt, block.tail_expr->span);
                                    chunk().emit_u8(static_cast<std::uint8_t>(*slot), block.tail_expr->span);
                                    emit_scope_defers_and_pop(block.tail_expr->span);
                                    return;
                                }
                            }
                            compile_expr(*asgn->value);
                            maybe_emit_clone(*asgn->value);
                            emit_set_local(*slot, block.tail_expr->span, /*pop_after=*/true);
                            emit_scope_defers_and_pop(block.tail_expr->span);
                            return;
                        }
                    }
                }
            }
            compile_expr(*block.tail_expr);
            chunk().emit_op(OpCode::Pop, block.tail_expr->span);
        }
        emit_scope_defers_and_pop(SourceSpan{});
    }

    void compile_stmt(const Stmt& stmt) {
        std::visit(
            Overloaded{
                [&](const VarDeclStmt& s) {
                    compile_expr(*s.initializer);
                    maybe_emit_clone(*s.initializer);
                    if (s.type && s.type->name == "float") {
                        chunk().emit_op(OpCode::CoerceFloat, s.initializer->span);
                    }
                    if (scopes_.empty()) {
                        const std::uint16_t name_idx = add_string_const(s.name);
                        chunk().emit_op(OpCode::DefineGlobal, stmt.span);
                        chunk().emit_u16(name_idx, stmt.span);
                    } else {
                        const std::uint16_t slot = declare_local(s.name);
                        emit_set_local(slot, stmt.span, /*pop_after=*/true);
                    }
                },
                [&](const ImportStmt&) {},
                [&](const InterfaceDeclStmt&) {},
                [&](const EnumDeclStmt&) {},
                [&](const FuncDeclStmt&) {},
                [&](const TypeDeclStmt&) {},
                [&](const ReturnStmt& s) {
                    if (s.value) {
                        compile_expr(*s.value);
                        if (fn_.return_type == "float") {
                            chunk().emit_op(OpCode::CoerceFloat, s.value->span);
                        }
                    } else {
                        chunk().emit_op(OpCode::Void, stmt.span);
                    }
                    chunk().emit_op(OpCode::Return, stmt.span);
                },
                [&](const WhileStmt& s) {
                    const auto loop_start = static_cast<std::uint16_t>(chunk().code.size());
                    loops_.push_back(LoopContext{.continue_ip = loop_start, .continue_jumps = {}, .break_jumps = {}, .body_scope_depth = scopes_.size() + 1});

                    const std::size_t exit_jump = emit_cond_jump_false(*s.condition);

                    compile_block(s.body, /*produce_value=*/false);

                    chunk().emit_op(OpCode::Jump, stmt.span);
                    chunk().emit_u16(loop_start, stmt.span);

                    const auto loop_end = static_cast<std::uint16_t>(chunk().code.size());
                    chunk().patch_jump(exit_jump, loop_end);
                    for (std::size_t brk : loops_.back().break_jumps) {
                        chunk().patch_jump(brk, loop_end);
                    }
                    loops_.pop_back();
                },
                [&](const LoopStmt& s) {
                    const auto loop_start = static_cast<std::uint16_t>(chunk().code.size());
                    loops_.push_back(LoopContext{.continue_ip = loop_start, .continue_jumps = {}, .break_jumps = {}, .body_scope_depth = scopes_.size() + 1});

                    compile_block(s.body, /*produce_value=*/false);

                    chunk().emit_op(OpCode::Jump, stmt.span);
                    chunk().emit_u16(loop_start, stmt.span);

                    const auto loop_end = static_cast<std::uint16_t>(chunk().code.size());
                    for (std::size_t brk : loops_.back().break_jumps) {
                        chunk().patch_jump(brk, loop_end);
                    }
                    loops_.pop_back();
                },
                [&](const ForStmt& s) {
                    push_scope();
                    loops_.push_back(LoopContext{.continue_ip = std::nullopt, .continue_jumps = {}, .break_jumps = {}, .body_scope_depth = scopes_.size() + 1});

                    if (const auto* range = std::get_if<RangeExpr>(&s.iterable->node)) {
                        const std::uint16_t idx_slot = next_local_slot_++;
                        const std::uint16_t end_slot = next_local_slot_++;
                        const std::uint16_t var_slot = declare_local(s.var_name);

                        compile_expr(*range->start);
                        emit_set_local(idx_slot, range->start->span, true);

                        compile_expr(*range->end);
                        emit_set_local(end_slot, range->end->span, true);

                        const auto cond_ip = static_cast<std::uint16_t>(chunk().code.size());
                        std::size_t exit_jump = 0;
                        if (idx_slot <= 255 && end_slot <= 255) {
                            chunk().emit_op(OpCode::LessLocalLocalJumpFalse, stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(idx_slot), stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(end_slot), stmt.span);
                            exit_jump = chunk().code.size();
                            chunk().emit_u16(0xFFFF, stmt.span);
                        } else {
                            emit_get_local(idx_slot, stmt.span);
                            emit_get_local(end_slot, stmt.span);
                            chunk().emit_op(OpCode::Less, stmt.span);
                            exit_jump = chunk().emit_jump(OpCode::JumpIfFalsePop, stmt.span);
                        }

                        emit_get_local(idx_slot, stmt.span);
                        emit_set_local(var_slot, stmt.span, true);

                        compile_block(s.body, /*produce_value=*/false);

                        const auto step_ip = static_cast<std::uint16_t>(chunk().code.size());
                        for (std::size_t cj : loops_.back().continue_jumps) {
                            chunk().patch_jump(cj, step_ip);
                        }
                        if (idx_slot <= 255) {
                            chunk().emit_op(OpCode::IncLocalInt, stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(idx_slot), stmt.span);
                        } else {
                            const std::uint16_t one_idx = chunk().add_constant(ConstantValue{std::int64_t{1}});
                            emit_get_local(idx_slot, stmt.span);
                            chunk().emit_op(OpCode::ConstNum, stmt.span);
                            chunk().emit_u16(one_idx, stmt.span);
                            chunk().emit_op(OpCode::Add, stmt.span);
                            emit_set_local(idx_slot, stmt.span, true);
                        }

                        chunk().emit_op(OpCode::Jump, stmt.span);
                        chunk().emit_u16(cond_ip, stmt.span);

                        const auto loop_end = static_cast<std::uint16_t>(chunk().code.size());
                        chunk().patch_jump(exit_jump, loop_end);
                        for (std::size_t brk : loops_.back().break_jumps) {
                            chunk().patch_jump(brk, loop_end);
                        }
                    } else {
                        // Iterate over a List expression
                        const std::uint16_t list_slot = next_local_slot_++;
                        const std::uint16_t idx_slot = next_local_slot_++;
                        const std::uint16_t var_slot = declare_local(s.var_name);

                        compile_expr(*s.iterable);
                        emit_set_local(list_slot, s.iterable->span, true);

                        const std::uint16_t zero_idx = chunk().add_constant(ConstantValue{std::int64_t{0}});
                        chunk().emit_op(OpCode::ConstNum, stmt.span);
                        chunk().emit_u16(zero_idx, stmt.span);
                        emit_set_local(idx_slot, stmt.span, true);

                        const auto cond_ip = static_cast<std::uint16_t>(chunk().code.size());
                        if (list_slot <= 255 && idx_slot <= 255 && var_slot <= 255) {
                            chunk().emit_op(OpCode::ListIterNext, stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(list_slot), stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(idx_slot), stmt.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(var_slot), stmt.span);
                            const std::size_t exit_jump = chunk().code.size();
                            chunk().emit_u16(0xFFFF, stmt.span);

                            loops_.back().continue_ip = cond_ip;
                            compile_block(s.body, /*produce_value=*/false);

                            chunk().emit_op(OpCode::Jump, stmt.span);
                            chunk().emit_u16(cond_ip, stmt.span);

                            const auto loop_end = static_cast<std::uint16_t>(chunk().code.size());
                            chunk().patch_jump(exit_jump, loop_end);
                            for (std::size_t brk : loops_.back().break_jumps) {
                                chunk().patch_jump(brk, loop_end);
                            }
                        } else {
                            emit_get_local(idx_slot, stmt.span);
                            emit_get_local(list_slot, stmt.span);
                            chunk().emit_op(OpCode::ListLen, stmt.span);
                            chunk().emit_op(OpCode::Less, stmt.span);
                            const std::size_t exit_jump = chunk().emit_jump(OpCode::JumpIfFalsePop, stmt.span);

                            emit_get_local(list_slot, stmt.span);
                            emit_get_local(idx_slot, stmt.span);
                            chunk().emit_op(OpCode::GetIndex, stmt.span);
                            chunk().emit_op(OpCode::CloneIfStruct, stmt.span);
                            emit_set_local(var_slot, stmt.span, true);

                            compile_block(s.body, /*produce_value=*/false);

                            const auto step_ip = static_cast<std::uint16_t>(chunk().code.size());
                            for (std::size_t cj : loops_.back().continue_jumps) {
                                chunk().patch_jump(cj, step_ip);
                            }
                            const std::uint16_t one_idx = chunk().add_constant(ConstantValue{std::int64_t{1}});
                            emit_get_local(idx_slot, stmt.span);
                            chunk().emit_op(OpCode::ConstNum, stmt.span);
                            chunk().emit_u16(one_idx, stmt.span);
                            chunk().emit_op(OpCode::Add, stmt.span);
                            emit_set_local(idx_slot, stmt.span, true);

                            chunk().emit_op(OpCode::Jump, stmt.span);
                            chunk().emit_u16(cond_ip, stmt.span);

                            const auto loop_end = static_cast<std::uint16_t>(chunk().code.size());
                            chunk().patch_jump(exit_jump, loop_end);
                            for (std::size_t brk : loops_.back().break_jumps) {
                                chunk().patch_jump(brk, loop_end);
                            }
                        }
                    }

                    loops_.pop_back();
                    pop_scope();
                },
                [&](const BreakStmt&) {
                    if (loops_.empty()) {
                        diagnostics_.error(stmt.span, "`break` outside of loop");
                        return;
                    }
                    if (any_defer_from_scope(loops_.back().body_scope_depth)) {
                        chunk().emit_op(OpCode::RunDefers, stmt.span);
                        chunk().emit_u8(static_cast<std::uint8_t>(loops_.back().body_scope_depth), stmt.span);
                    }
                    const std::size_t jmp = chunk().emit_jump(OpCode::Jump, stmt.span);
                    loops_.back().break_jumps.push_back(jmp);
                },
                [&](const ContinueStmt&) {
                    if (loops_.empty()) {
                        diagnostics_.error(stmt.span, "`continue` outside of loop");
                        return;
                    }
                    if (any_defer_from_scope(loops_.back().body_scope_depth)) {
                        chunk().emit_op(OpCode::RunDefers, stmt.span);
                        chunk().emit_u8(static_cast<std::uint8_t>(loops_.back().body_scope_depth), stmt.span);
                    }
                    if (loops_.back().continue_ip) {
                        chunk().emit_op(OpCode::Jump, stmt.span);
                        chunk().emit_u16(*loops_.back().continue_ip, stmt.span);
                    } else {
                        const std::size_t jmp = chunk().emit_jump(OpCode::Jump, stmt.span);
                        loops_.back().continue_jumps.push_back(jmp);
                    }
                },
                [&](const DeferStmt& s) {
                    const auto captures = visible_locals();
                    const std::string helper_name = std::format("__defer_{}", synthetic_counter_++);

                    FunctionCompiler sub(
                        helper_name,
                        /*is_top_level=*/false,
                        /*is_method=*/false,
                        known_types_,
                        known_functions_,
                        known_enums_,
                        module_out_,
                        synthetic_counter_,
                        diagnostics_
                    );
                    module_out_.functions[helper_name] = sub.compile_captured_block(s.body, captures, stmt.span);

                    for (const auto& cap : captures) {
                        emit_get_local(cap.parent_slot, stmt.span);
                    }
                    const std::uint16_t fn_idx = add_string_const(helper_name);
                    const std::uint8_t cur_scope = static_cast<std::uint8_t>(scopes_.size());
                    if (!scope_has_defer_.empty()) {
                        scope_has_defer_.back() = true;
                    }
                    chunk().emit_op(OpCode::PushDefer, stmt.span);
                    chunk().emit_u16(fn_idx, stmt.span);
                    chunk().emit_u8(static_cast<std::uint8_t>(captures.size()), stmt.span);
                    chunk().emit_u8(cur_scope, stmt.span);
                },
                [&](const ExprStmt& s) {
                    // Fast fused statement-level `i = i + 1` or `i += 1` -> `IncLocalInt`!
                    if (const auto* asgn = std::get_if<AssignExpr>(&s.expr->node)) {
                        if (const auto* ident = std::get_if<IdentifierExpr>(&asgn->target->node)) {
                            if (auto slot = resolve_local(ident->name); slot && *slot <= 255) {
                                if (asgn->op == TokenKind::PlusEqual) {
                                    if (const auto* iv = std::get_if<IntLiteralExpr>(&asgn->value->node); iv && iv->value == 1) {
                                        chunk().emit_op(OpCode::IncLocalInt, stmt.span);
                                        chunk().emit_u8(static_cast<std::uint8_t>(*slot), stmt.span);
                                        return;
                                    }
                                } else if (asgn->op == TokenKind::Equal) {
                                    if (const auto* bin = std::get_if<BinaryExpr>(&asgn->value->node);
                                        bin && bin->op == TokenKind::Plus) {
                                        const auto* lid = std::get_if<IdentifierExpr>(&bin->left->node);
                                        const auto* riv = std::get_if<IntLiteralExpr>(&bin->right->node);
                                        if (lid && lid->name == ident->name && riv && riv->value == 1) {
                                            chunk().emit_op(OpCode::IncLocalInt, stmt.span);
                                            chunk().emit_u8(static_cast<std::uint8_t>(*slot), stmt.span);
                                            return;
                                        }
                                    }
                                    // Fast statement-level `x = expr` -> `SetLocalPopByte` (avoids separate `Pop`)
                                    compile_expr(*asgn->value);
                                    maybe_emit_clone(*asgn->value);
                                    emit_set_local(*slot, stmt.span, /*pop_after=*/true);
                                    return;
                                }
                            }
                        }
                    }
                    compile_expr(*s.expr);
                    chunk().emit_op(OpCode::Pop, stmt.span);
                },
            },
            stmt.node
        );
    }

    void emit_compound_op(TokenKind op, SourceSpan span) {
        switch (op) {
            case TokenKind::PlusEqual: chunk().emit_op(OpCode::Add, span); break;
            case TokenKind::MinusEqual: chunk().emit_op(OpCode::Sub, span); break;
            case TokenKind::StarEqual: chunk().emit_op(OpCode::Mul, span); break;
            case TokenKind::SlashEqual: chunk().emit_op(OpCode::Div, span); break;
            default: break;
        }
    }

    void compile_expr(const Expr& expr) {
        std::visit(
            Overloaded{
                [&](const IntLiteralExpr& e) {
                    const std::uint16_t idx = chunk().add_constant(ConstantValue{e.value});
                    chunk().emit_op(OpCode::ConstNum, expr.span);
                    chunk().emit_u16(idx, expr.span);
                },
                [&](const FloatLiteralExpr& e) {
                    const std::uint16_t idx = chunk().add_constant(ConstantValue{e.value});
                    chunk().emit_op(OpCode::ConstNum, expr.span);
                    chunk().emit_u16(idx, expr.span);
                },
                [&](const BoolLiteralExpr& e) {
                    chunk().emit_op(e.value ? OpCode::True : OpCode::False, expr.span);
                },
                [&](const NoneLiteralExpr&) {
                    chunk().emit_op(OpCode::None, expr.span);
                },
                [&](const StringLiteralExpr& e) {
                    const std::uint16_t idx = add_string_const(e.value);
                    chunk().emit_op(OpCode::Constant, expr.span);
                    chunk().emit_u16(idx, expr.span);
                },
                [&](const InterpolatedStringExpr& e) {
                    if (e.parts.empty()) {
                        const std::uint16_t idx = add_string_const("");
                        chunk().emit_op(OpCode::Constant, expr.span);
                        chunk().emit_u16(idx, expr.span);
                        return;
                    }
                    for (std::size_t i = 0; i < e.parts.size(); ++i) {
                        compile_expr(*e.parts[i]);
                        const bool has_fmt = (i < e.formats.size() && !e.formats[i].empty());
                        if (has_fmt) {
                            const std::uint16_t fidx = add_string_const(e.formats[i]);
                            chunk().emit_op(OpCode::Constant, e.parts[i]->span);
                            chunk().emit_u16(fidx, e.parts[i]->span);
                            chunk().emit_op(OpCode::CallBuiltin, e.parts[i]->span);
                            chunk().emit_u8(static_cast<std::uint8_t>(BuiltinId::FormatVal), e.parts[i]->span);
                            chunk().emit_u8(2, e.parts[i]->span);
                        } else if (!std::holds_alternative<StringLiteralExpr>(e.parts[i]->node)) {
                            chunk().emit_op(OpCode::CallBuiltin, e.parts[i]->span);
                            chunk().emit_u8(static_cast<std::uint8_t>(BuiltinId::Str), e.parts[i]->span);
                            chunk().emit_u8(1, e.parts[i]->span);
                        }
                        if (i > 0) {
                            chunk().emit_op(OpCode::Add, expr.span);
                        }
                    }
                },
                [&](const ListLiteralExpr& e) {
                    for (const auto& elem : e.elements) {
                        compile_expr(*elem);
                        chunk().emit_op(OpCode::CloneIfStruct, elem->span);
                    }
                    chunk().emit_op(OpCode::MakeList, expr.span);
                    chunk().emit_u16(static_cast<std::uint16_t>(e.elements.size()), expr.span);
                },
                [&](const MapLiteralExpr& e) {
                    for (const auto& [k, v] : e.entries) {
                        compile_expr(*k);
                        compile_expr(*v);
                        chunk().emit_op(OpCode::CloneIfStruct, v->span);
                    }
                    chunk().emit_op(OpCode::MakeMap, expr.span);
                    chunk().emit_u16(static_cast<std::uint16_t>(e.entries.size()), expr.span);
                },
                [&](const RangeExpr&) {
                    diagnostics_.error(expr.span, "range expressions (`a..b`) can only be used in `for` loops");
                },
                [&](const IndexExpr& e) {
                    compile_expr(*e.object);
                    compile_expr(*e.index);
                    chunk().emit_op(OpCode::GetIndex, expr.span);
                },
                [&](const EnumVariantExpr& e) {
                    std::uint16_t tag = 0;
                    if (auto eit = known_enums_.find(e.enum_name); eit != known_enums_.end()) {
                        if (auto vit = eit->second.find(e.variant_name); vit != eit->second.end()) {
                            tag = vit->second;
                        }
                    }
                    const std::uint16_t eidx = add_string_const(e.enum_name);
                    const std::uint16_t vidx = add_string_const(e.variant_name);
                    chunk().emit_op(OpCode::MakeEnum, expr.span);
                    chunk().emit_u16(eidx, expr.span);
                    chunk().emit_u16(vidx, expr.span);
                    chunk().emit_u16(tag, expr.span);
                },
                [&](const IdentifierExpr& e) {
                    if (auto slot = resolve_local(e.name)) {
                        emit_get_local(*slot, expr.span);
                    } else if (known_functions_.contains(e.name)) {
                        const std::uint16_t fn_idx = add_string_const(e.name);
                        chunk().emit_op(OpCode::MakeClosure, expr.span);
                        chunk().emit_u16(fn_idx, expr.span);
                        chunk().emit_u8(0, expr.span);
                    } else {
                        const std::uint16_t idx = add_string_const(e.name);
                        chunk().emit_op(OpCode::GetGlobal, expr.span);
                        chunk().emit_u16(idx, expr.span);
                    }
                },
                [&](const SelfExpr&) {
                    const auto slot = resolve_local("self").value_or(0);
                    emit_get_local(slot, expr.span);
                },
                [&](const MemberExpr& e) {
                    const std::uint16_t field_idx = add_string_const(e.member);
                    if (std::holds_alternative<SelfExpr>(e.object->node) && resolve_local("self").value_or(0) == 0) {
                        chunk().emit_op(OpCode::GetSelfField, expr.span);
                        chunk().emit_u16(field_idx, expr.span);
                        return;
                    }
                    if (const auto* id = std::get_if<IdentifierExpr>(&e.object->node)) {
                        if (auto slot = resolve_local(id->name); slot && *slot <= 255) {
                            chunk().emit_op(OpCode::GetLocalField, expr.span);
                            chunk().emit_u8(static_cast<std::uint8_t>(*slot), expr.span);
                            chunk().emit_u16(field_idx, expr.span);
                            return;
                        }
                    }
                    compile_expr(*e.object);
                    chunk().emit_op(OpCode::GetField, expr.span);
                    chunk().emit_u16(field_idx, expr.span);
                },
                [&](const SafeMemberExpr& e) {
                    compile_expr(*e.object);
                    const std::size_t skip_jmp = chunk().emit_jump(OpCode::JumpIfNone, expr.span);
                    const std::uint16_t field_idx = add_string_const(e.member);
                    chunk().emit_op(OpCode::GetField, expr.span);
                    chunk().emit_u16(field_idx, expr.span);
                    chunk().patch_jump(skip_jmp, static_cast<std::uint16_t>(chunk().code.size()));
                },
                [&](const CoalesceExpr& e) {
                    const std::size_t fail_jmp = chunk().emit_jump(OpCode::PushFailHandler, expr.span);
                    compile_expr(*e.left);
                    chunk().emit_op(OpCode::PopFailHandler, expr.span);
                    const std::size_t done_jmp = chunk().emit_jump(OpCode::JumpIfNotNone, expr.span);
                    chunk().emit_op(OpCode::Pop, expr.span);
                    chunk().patch_jump(fail_jmp, static_cast<std::uint16_t>(chunk().code.size()));
                    compile_expr(*e.right);
                    chunk().patch_jump(done_jmp, static_cast<std::uint16_t>(chunk().code.size()));
                },
                [&](const UnaryExpr& e) {
                    compile_expr(*e.operand);
                    if (e.op == TokenKind::Minus) {
                        chunk().emit_op(OpCode::Negate, expr.span);
                    } else if (e.op == TokenKind::Bang) {
                        chunk().emit_op(OpCode::Not, expr.span);
                    }
                },
                [&](const TryExpr& e) {
                    compile_expr(*e.operand);
                    if (const auto* call = std::get_if<CallExpr>(&e.operand->node)) {
                        // `map.get(k)` emits `OpCode::MapGet`, which unwinds directly on miss (never pushes `none`)!
                        bool direct_fail = false;
                        if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
                            if (mem->member == "get" && call->args.size() == 1) direct_fail = true;
                        } else if (const auto* id = std::get_if<IdentifierExpr>(&call->callee->node)) {
                            if (id->name == "from_json") direct_fail = true;
                        }
                        if (!direct_fail) {
                            chunk().emit_op(OpCode::FailIfNone, expr.span);
                        }
                    } else {
                        chunk().emit_op(OpCode::FailIfFalse, expr.span);
                    }
                },
                [&](const BinaryExpr& e) {
                    if (e.op == TokenKind::AmpAmp) {
                        compile_expr(*e.left);
                        const std::size_t short_jmp = chunk().emit_jump(OpCode::JumpIfFalse, expr.span);
                        chunk().emit_op(OpCode::Pop, expr.span);
                        compile_expr(*e.right);
                        chunk().patch_jump(short_jmp, static_cast<std::uint16_t>(chunk().code.size()));
                        return;
                    }
                    if (e.op == TokenKind::PipePipe) {
                        compile_expr(*e.left);
                        const std::size_t short_jmp = chunk().emit_jump(OpCode::JumpIfTrue, expr.span);
                        chunk().emit_op(OpCode::Pop, expr.span);
                        compile_expr(*e.right);
                        chunk().patch_jump(short_jmp, static_cast<std::uint16_t>(chunk().code.size()));
                        return;
                    }

                    // Fused `local + imm` / `local - imm` (0..255) superinstructions
                    if (e.op == TokenKind::Plus || e.op == TokenKind::Minus) {
                        if (const auto* id = std::get_if<IdentifierExpr>(&e.left->node)) {
                            if (const auto* iv = std::get_if<IntLiteralExpr>(&e.right->node);
                                iv && iv->value >= 0 && iv->value <= 255) {
                                if (auto slot = resolve_local(id->name); slot && *slot <= 255) {
                                    chunk().emit_op(
                                        e.op == TokenKind::Plus ? OpCode::AddLocalConstInt : OpCode::SubLocalConstInt,
                                        expr.span
                                    );
                                    chunk().emit_u8(static_cast<std::uint8_t>(*slot), expr.span);
                                    chunk().emit_u8(static_cast<std::uint8_t>(iv->value), expr.span);
                                    return;
                                }
                            }
                        }
                    }

                    compile_expr(*e.left);
                    compile_expr(*e.right);
                    switch (e.op) {
                        case TokenKind::Plus: chunk().emit_op(OpCode::Add, expr.span); break;
                        case TokenKind::Minus: chunk().emit_op(OpCode::Sub, expr.span); break;
                        case TokenKind::Star: chunk().emit_op(OpCode::Mul, expr.span); break;
                        case TokenKind::Slash: chunk().emit_op(OpCode::Div, expr.span); break;
                        case TokenKind::Percent: chunk().emit_op(OpCode::Mod, expr.span); break;
                        case TokenKind::EqualEqual: chunk().emit_op(OpCode::Equal, expr.span); break;
                        case TokenKind::BangEqual: chunk().emit_op(OpCode::NotEqual, expr.span); break;
                        case TokenKind::Less: chunk().emit_op(OpCode::Less, expr.span); break;
                        case TokenKind::LessEqual: chunk().emit_op(OpCode::LessEqual, expr.span); break;
                        case TokenKind::Greater: chunk().emit_op(OpCode::Greater, expr.span); break;
                        case TokenKind::GreaterEqual: chunk().emit_op(OpCode::GreaterEqual, expr.span); break;
                        default: break;
                    }
                },
                [&](const AssignExpr& e) {
                    if (const auto* ident = std::get_if<IdentifierExpr>(&e.target->node)) {
                        const auto local_slot = resolve_local(ident->name);
                        if (e.op == TokenKind::Equal) {
                            compile_expr(*e.value);
                            maybe_emit_clone(*e.value);
                        } else {
                            if (local_slot) {
                                emit_get_local(*local_slot, e.target->span);
                            } else {
                                const std::uint16_t idx = add_string_const(ident->name);
                                chunk().emit_op(OpCode::GetGlobal, e.target->span);
                                chunk().emit_u16(idx, e.target->span);
                            }
                            compile_expr(*e.value);
                            emit_compound_op(e.op, expr.span);
                        }

                        if (local_slot) {
                            emit_set_local(*local_slot, expr.span, /*pop_after=*/false);
                        } else {
                            const std::uint16_t idx = add_string_const(ident->name);
                            chunk().emit_op(OpCode::SetGlobal, expr.span);
                            chunk().emit_u16(idx, expr.span);
                        }
                        return;
                    }

                    if (const auto* mem = std::get_if<MemberExpr>(&e.target->node)) {
                        const std::uint16_t field_idx = add_string_const(mem->member);
                        if (e.op == TokenKind::Equal &&
                            std::holds_alternative<SelfExpr>(mem->object->node) &&
                            resolve_local("self").value_or(0) == 0) {
                            compile_expr(*e.value);
                            maybe_emit_clone(*e.value);
                            chunk().emit_op(OpCode::SetSelfField, expr.span);
                            chunk().emit_u16(field_idx, expr.span);
                            return;
                        }
                        compile_expr(*mem->object);
                        if (e.op == TokenKind::Equal) {
                            compile_expr(*e.value);
                            maybe_emit_clone(*e.value);
                        } else {
                            chunk().emit_op(OpCode::Dup, e.target->span);
                            chunk().emit_op(OpCode::GetField, e.target->span);
                            chunk().emit_u16(field_idx, e.target->span);
                            compile_expr(*e.value);
                            emit_compound_op(e.op, expr.span);
                        }
                        chunk().emit_op(OpCode::SetField, expr.span);
                        chunk().emit_u16(field_idx, expr.span);
                        return;
                    }

                    if (const auto* idx = std::get_if<IndexExpr>(&e.target->node)) {
                        if (e.op == TokenKind::Equal) {
                            compile_expr(*idx->object);
                            compile_expr(*idx->index);
                            compile_expr(*e.value);
                            chunk().emit_op(OpCode::CloneIfStruct, e.value->span);
                            chunk().emit_op(OpCode::SetIndex, expr.span);
                        } else {
                            const std::uint16_t obj_slot = next_local_slot_++;
                            const std::uint16_t idx_slot = next_local_slot_++;
                            compile_expr(*idx->object);
                            chunk().emit_op(OpCode::SetLocal, idx->object->span);
                            chunk().emit_u16(obj_slot, idx->object->span);
                            chunk().emit_op(OpCode::Pop, idx->object->span);

                            compile_expr(*idx->index);
                            chunk().emit_op(OpCode::SetLocal, idx->index->span);
                            chunk().emit_u16(idx_slot, idx->index->span);
                            chunk().emit_op(OpCode::Pop, idx->index->span);

                            chunk().emit_op(OpCode::GetLocal, expr.span);
                            chunk().emit_u16(obj_slot, expr.span);
                            chunk().emit_op(OpCode::GetLocal, expr.span);
                            chunk().emit_u16(idx_slot, expr.span);

                            chunk().emit_op(OpCode::GetLocal, expr.span);
                            chunk().emit_u16(obj_slot, expr.span);
                            chunk().emit_op(OpCode::GetLocal, expr.span);
                            chunk().emit_u16(idx_slot, expr.span);
                            chunk().emit_op(OpCode::GetIndex, expr.span);

                            compile_expr(*e.value);
                            emit_compound_op(e.op, expr.span);
                            chunk().emit_op(OpCode::SetIndex, expr.span);
                        }
                        return;
                    }

                    diagnostics_.error(expr.span, "unsupported assignment target in bytecode compiler");
                },
                [&](const CallExpr& e) {
                    const auto argc = static_cast<std::uint8_t>(e.args.size());

                    // Signal emission: `obj.signal_name.emit(args...)`
                    if (const auto* outer_mem = std::get_if<MemberExpr>(&e.callee->node)) {
                        if (outer_mem->member == "emit") {
                            if (const auto* sig_mem = std::get_if<MemberExpr>(&outer_mem->object->node)) {
                                compile_expr(*sig_mem->object);
                                for (const auto& arg : e.args) {
                                    compile_expr(*arg);
                                    chunk().emit_op(OpCode::CloneIfStruct, arg->span);
                                }
                                const std::uint16_t sig_idx = add_string_const(sig_mem->member);
                                chunk().emit_op(OpCode::EmitSignal, expr.span);
                                chunk().emit_u16(sig_idx, expr.span);
                                chunk().emit_u8(argc, expr.span);
                                return;
                            }
                        }
                        if (outer_mem->member == "connect" && argc == 1) {
                            if (const auto* sig_mem = std::get_if<MemberExpr>(&outer_mem->object->node)) {
                                compile_expr(*sig_mem->object);
                                compile_expr(*e.args[0]);
                                const std::uint16_t sig_idx = add_string_const(sig_mem->member);
                                chunk().emit_op(OpCode::ConnectSignal, expr.span);
                                chunk().emit_u16(sig_idx, expr.span);
                                return;
                            }
                        }

                        // Built-in list methods (`list.push(x)`, `list.pop()`, `list.len()`, `list.is_empty()`)
                        if (outer_mem->member == "push" && argc == 1) {
                            compile_expr(*outer_mem->object);
                            compile_expr(*e.args[0]);
                            maybe_emit_clone(*e.args[0]);
                            chunk().emit_op(OpCode::ListPush, expr.span);
                            return;
                        }
                        if (outer_mem->member == "pop" && argc == 0) {
                            compile_expr(*outer_mem->object);
                            chunk().emit_op(OpCode::ListPop, expr.span);
                            return;
                        }
                        if (outer_mem->member == "len" && argc == 0) {
                            compile_expr(*outer_mem->object);
                            chunk().emit_op(OpCode::ListLen, expr.span);
                            return;
                        }
                        if (outer_mem->member == "is_empty" && argc == 0) {
                            compile_expr(*outer_mem->object);
                            chunk().emit_op(OpCode::ListLen, expr.span);
                            const std::uint16_t zero_idx = chunk().add_constant(ConstantValue{std::int64_t{0}});
                            chunk().emit_op(OpCode::Constant, expr.span);
                            chunk().emit_u16(zero_idx, expr.span);
                            chunk().emit_op(OpCode::Equal, expr.span);
                            return;
                        }
                        // Built-in Map methods (`map.get(k)`, `map.set(k, v)`, `map.has(k)`, `map.remove(k)`)
                        if (outer_mem->member == "get" && argc == 1) {
                            compile_expr(*outer_mem->object);
                            compile_expr(*e.args[0]);
                            chunk().emit_op(OpCode::MapGet, expr.span);
                            return;
                        }
                        if (outer_mem->member == "set" && argc == 2) {
                            compile_expr(*outer_mem->object);
                            compile_expr(*e.args[0]);
                            compile_expr(*e.args[1]);
                            chunk().emit_op(OpCode::CloneIfStruct, e.args[1]->span);
                            chunk().emit_op(OpCode::SetIndex, expr.span);
                            chunk().emit_op(OpCode::Pop, expr.span);
                            chunk().emit_op(OpCode::Void, expr.span);
                            return;
                        }
                        if (outer_mem->member == "has" && argc == 1) {
                            compile_expr(*outer_mem->object);
                            compile_expr(*e.args[0]);
                            chunk().emit_op(OpCode::MapHas, expr.span);
                            return;
                        }
                        if (outer_mem->member == "remove" && argc == 1) {
                            compile_expr(*outer_mem->object);
                            compile_expr(*e.args[0]);
                            chunk().emit_op(OpCode::MapRemove, expr.span);
                            return;
                        }

                        // Method call: `receiver.method(args...)`
                        compile_expr(*outer_mem->object);
                        for (const auto& arg : e.args) {
                            compile_expr(*arg);
                            // Function/method parameters are immutable `let`; local structs need no defensive clone!
                            const auto* aid = std::get_if<IdentifierExpr>(&arg->node);
                            if (!(aid && resolve_local(aid->name).has_value())) {
                                maybe_emit_clone(*arg);
                            }
                        }
                        const std::uint16_t m_idx = add_string_const(outer_mem->member);
                        chunk().emit_op(OpCode::CallMethod, expr.span);
                        chunk().emit_u16(m_idx, expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    // Tagged-union enum variant construction: `Damage::Crit(80.0, "Headshot")`
                    if (const auto* ev = std::get_if<EnumVariantExpr>(&e.callee->node)) {
                        for (const auto& arg : e.args) {
                            compile_expr(*arg);
                            maybe_emit_clone(*arg);
                        }
                        std::uint16_t tag = 0;
                        if (auto eit = known_enums_.find(ev->enum_name); eit != known_enums_.end()) {
                            if (auto vit = eit->second.find(ev->variant_name); vit != eit->second.end()) {
                                tag = vit->second;
                            }
                        }
                        const std::uint16_t eidx = add_string_const(ev->enum_name);
                        const std::uint16_t vidx = add_string_const(ev->variant_name);
                        chunk().emit_op(OpCode::MakeEnumPayload, expr.span);
                        chunk().emit_u16(eidx, expr.span);
                        chunk().emit_u16(vidx, expr.span);
                        chunk().emit_u16(tag, expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    const auto* ident = std::get_if<IdentifierExpr>(&e.callee->node);
                    if (!ident) {
                        compile_expr(*e.callee);
                        for (const auto& arg : e.args) {
                            compile_expr(*arg);
                            maybe_emit_clone(*arg);
                        }
                        chunk().emit_op(OpCode::CallValue, expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    // Local variable holding a closure/function value: `cb(args...)`
                    if (auto local_slot = resolve_local(ident->name)) {
                        emit_get_local(*local_slot, e.callee->span);
                        for (const auto& arg : e.args) {
                            compile_expr(*arg);
                            maybe_emit_clone(*arg);
                        }
                        chunk().emit_op(OpCode::CallValue, expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    // Built-in `<suspends>` timer: `sleep(seconds)`
                    if (ident->name == "sleep" && e.args.size() == 1) {
                        compile_expr(*e.args[0]);
                        chunk().emit_op(OpCode::Sleep, expr.span);
                        return;
                    }

                    // Built-in weak reference constructor: `Weak<T>(obj)` / `weak(obj)`
                    if ((ident->name == "Weak" || ident->name == "weak") && e.args.size() == 1) {
                        compile_expr(*e.args[0]);
                        chunk().emit_op(OpCode::MakeWeak, expr.span);
                        return;
                    }

                    // Built-in JSON deserialization: `from_json<T>(json_str)` (<decides>)
                    if (ident->name == "from_json" && e.args.size() == 1 && !e.type_args.empty()) {
                        compile_expr(*e.args[0]);
                        std::string tname = e.type_args[0].name;
                        if (e.type_args[0].optional) tname += "?";
                        const std::uint16_t tidx = add_string_const(tname);
                        chunk().emit_op(OpCode::FromJson, expr.span);
                        chunk().emit_u16(tidx, expr.span);
                        return;
                    }

                    const bool is_ctor = known_types_.contains(ident->name);
                    for (const auto& arg : e.args) {
                        compile_expr(*arg);
                        if (is_ctor) {
                            maybe_emit_clone(*arg);
                        } else {
                            // Function parameters are immutable `let`; local structs need no defensive clone!
                            const auto* aid = std::get_if<IdentifierExpr>(&arg->node);
                            if (!(aid && resolve_local(aid->name).has_value())) {
                                maybe_emit_clone(*arg);
                            }
                        }
                    }

                    if (auto bid = lookup_builtin(ident->name)) {
                        chunk().emit_op(OpCode::CallBuiltin, expr.span);
                        chunk().emit_u8(static_cast<std::uint8_t>(*bid), expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    const std::uint16_t name_idx = add_string_const(ident->name);
                    if (is_ctor) {
                        chunk().emit_op(OpCode::Construct, expr.span);
                        chunk().emit_u16(name_idx, expr.span);
                        chunk().emit_u8(argc, expr.span);
                        return;
                    }

                    chunk().emit_op(OpCode::Call, expr.span);
                    chunk().emit_u16(name_idx, expr.span);
                    chunk().emit_u8(argc, expr.span);
                },
                [&](const BlockExpr& e) {
                    compile_block(e, /*produce_value=*/true);
                },
                [&](const IfExpr& e) {
                    const std::size_t else_jump = emit_cond_jump_false(*e.condition);

                    compile_block(e.then_branch, /*produce_value=*/true);
                    const std::size_t end_jump = chunk().emit_jump(OpCode::Jump, expr.span);

                    chunk().patch_jump(else_jump, static_cast<std::uint16_t>(chunk().code.size()));
                    if (e.else_branch) {
                        compile_expr(**e.else_branch);
                    } else {
                        chunk().emit_op(OpCode::Void, expr.span);
                    }
                    chunk().patch_jump(end_jump, static_cast<std::uint16_t>(chunk().code.size()));
                },
                [&](const IfLetExpr& e) {
                    const std::size_t fail_jump = chunk().emit_jump(OpCode::PushFailHandler, expr.span);

                    compile_expr(*e.failable_expr);
                    chunk().emit_op(OpCode::FailIfNone, expr.span);
                    chunk().emit_op(OpCode::PopFailHandler, expr.span);

                    push_scope();
                    const std::uint16_t bound_slot = declare_local(e.binding_name);
                    maybe_emit_clone(*e.failable_expr);
                    emit_set_local(bound_slot, expr.span, /*pop_after=*/true);

                    compile_block(e.then_branch, /*produce_value=*/true);
                    pop_scope();

                    const std::size_t end_jump = chunk().emit_jump(OpCode::Jump, expr.span);

                    chunk().patch_jump(fail_jump, static_cast<std::uint16_t>(chunk().code.size()));
                    if (e.else_branch) {
                        compile_expr(**e.else_branch);
                    } else {
                        chunk().emit_op(OpCode::Void, expr.span);
                    }
                    chunk().patch_jump(end_jump, static_cast<std::uint16_t>(chunk().code.size()));
                },
                [&](const MatchExpr& e) {
                    const std::uint16_t subj_slot = next_local_slot_++;
                    compile_expr(*e.subject);
                    chunk().emit_op(OpCode::SetLocal, e.subject->span);
                    chunk().emit_u16(subj_slot, e.subject->span);
                    chunk().emit_op(OpCode::Pop, e.subject->span);

                    std::vector<std::size_t> end_jumps;
                    for (const auto& arm : e.arms) {
                        if (arm.pattern) {
                            const auto* ev_pat = std::get_if<EnumVariantExpr>(&(*arm.pattern)->node);
                            if (ev_pat && !arm.bindings.empty()) {
                                std::uint16_t tag = 0;
                                if (auto eit = known_enums_.find(ev_pat->enum_name); eit != known_enums_.end()) {
                                    if (auto vit = eit->second.find(ev_pat->variant_name); vit != eit->second.end()) {
                                        tag = vit->second;
                                    }
                                }
                                chunk().emit_op(OpCode::GetLocal, arm.span);
                                chunk().emit_u16(subj_slot, arm.span);
                                chunk().emit_op(OpCode::GetEnumTag, arm.span);
                                const std::uint16_t tidx = chunk().add_constant(ConstantValue{static_cast<std::int64_t>(tag)});
                                chunk().emit_op(OpCode::ConstNum, arm.span);
                                chunk().emit_u16(tidx, arm.span);
                                chunk().emit_op(OpCode::Equal, arm.span);
                                const std::size_t next_arm = chunk().emit_jump(OpCode::JumpIfFalsePop, arm.span);

                                push_scope();
                                for (std::size_t bi = 0; bi < arm.bindings.size(); ++bi) {
                                    if (arm.bindings[bi] == "_") continue;
                                    const std::uint16_t bslot = declare_local(arm.bindings[bi]);
                                    chunk().emit_op(OpCode::GetLocal, arm.span);
                                    chunk().emit_u16(subj_slot, arm.span);
                                    chunk().emit_op(OpCode::GetEnumField, arm.span);
                                    chunk().emit_u8(static_cast<std::uint8_t>(bi), arm.span);
                                    emit_set_local(bslot, arm.span, /*pop_after=*/true);
                                }
                                compile_expr(*arm.body);
                                pop_scope();
                                end_jumps.push_back(chunk().emit_jump(OpCode::Jump, arm.span));
                                chunk().patch_jump(next_arm, static_cast<std::uint16_t>(chunk().code.size()));
                            } else {
                                chunk().emit_op(OpCode::GetLocal, arm.span);
                                chunk().emit_u16(subj_slot, arm.span);
                                compile_expr(**arm.pattern);
                                chunk().emit_op(OpCode::Equal, arm.span);
                                const std::size_t next_arm = chunk().emit_jump(OpCode::JumpIfFalsePop, arm.span);
                                compile_expr(*arm.body);
                                end_jumps.push_back(chunk().emit_jump(OpCode::Jump, arm.span));
                                chunk().patch_jump(next_arm, static_cast<std::uint16_t>(chunk().code.size()));
                            }
                        } else {
                            // Wildcard `_ => body`
                            compile_expr(*arm.body);
                            end_jumps.push_back(chunk().emit_jump(OpCode::Jump, arm.span));
                        }
                    }

                    // Fallback if no arm matched
                    chunk().emit_op(OpCode::Void, expr.span);
                    const auto match_end = static_cast<std::uint16_t>(chunk().code.size());
                    for (std::size_t ej : end_jumps) {
                        chunk().patch_jump(ej, match_end);
                    }
                },
                [&](const AwaitExpr& e) {
                    const auto* mem = std::get_if<MemberExpr>(&e.signal_expr->node);
                    if (!mem) {
                        diagnostics_.error(e.signal_expr->span, "`await` expects `obj.signal`");
                        return;
                    }
                    compile_expr(*mem->object);
                    const std::uint16_t sig_idx = add_string_const(mem->member);
                    chunk().emit_op(OpCode::AwaitSignal, expr.span);
                    chunk().emit_u16(sig_idx, expr.span);
                },
                [&](const SpawnExpr& e) {
                    const auto captures = visible_locals();
                    const std::string helper_name = std::format("__spawn_{}", synthetic_counter_++);

                    FunctionCompiler sub(
                        helper_name,
                        /*is_top_level=*/false,
                        /*is_method=*/false,
                        known_types_,
                        known_functions_,
                        known_enums_,
                        module_out_,
                        synthetic_counter_,
                        diagnostics_
                    );
                    module_out_.functions[helper_name] = sub.compile_captured_expr(*e.body, captures);

                    for (const auto& cap : captures) {
                        chunk().emit_op(OpCode::GetLocal, expr.span);
                        chunk().emit_u16(cap.parent_slot, expr.span);
                    }
                    const std::uint16_t fn_idx = add_string_const(helper_name);
                    chunk().emit_op(e.is_branch ? OpCode::Branch : OpCode::Spawn, expr.span);
                    chunk().emit_u16(fn_idx, expr.span);
                    chunk().emit_u8(static_cast<std::uint8_t>(captures.size()), expr.span);
                },
                [&](const ConcurrencyExpr& e) {
                    if (e.branches.empty()) {
                        chunk().emit_op(OpCode::Void, expr.span);
                        return;
                    }

                    const auto captures = visible_locals();
                    std::vector<std::uint16_t> branch_fn_consts;
                    branch_fn_consts.reserve(e.branches.size());

                    const char* prefix = (e.kind == ConcurrencyKind::Race) ? "race"
                        : (e.kind == ConcurrencyKind::Sync ? "sync" : "rush");
                    for (const auto& branch_stmt : e.branches) {
                        const std::string helper_name = std::format(
                            "__{}_{}",
                            prefix,
                            synthetic_counter_++
                        );
                        FunctionCompiler sub(
                            helper_name,
                            /*is_top_level=*/false,
                            /*is_method=*/false,
                            known_types_,
                            known_functions_,
                            known_enums_,
                            module_out_,
                            synthetic_counter_,
                            diagnostics_
                        );
                        module_out_.functions[helper_name] = sub.compile_captured_stmt(*branch_stmt, captures);
                        branch_fn_consts.push_back(add_string_const(helper_name));
                    }

                    for (const auto& cap : captures) {
                        chunk().emit_op(OpCode::GetLocal, expr.span);
                        chunk().emit_u16(cap.parent_slot, expr.span);
                    }

                    const std::uint8_t mode = (e.kind == ConcurrencyKind::Race) ? 0
                        : (e.kind == ConcurrencyKind::Sync ? 1 : 2);
                    chunk().emit_op(OpCode::JoinConcurrency, expr.span);
                    chunk().emit_u8(mode, expr.span);
                    chunk().emit_u8(static_cast<std::uint8_t>(branch_fn_consts.size()), expr.span);
                    chunk().emit_u8(static_cast<std::uint8_t>(captures.size()), expr.span);
                    for (std::uint16_t fn_idx : branch_fn_consts) {
                        chunk().emit_u16(fn_idx, expr.span);
                    }
                },
                [&](const LambdaExpr& e) {
                    const auto captures = visible_locals();
                    const std::string helper_name = std::format("__lambda_{}", synthetic_counter_++);
                    FunctionCompiler sub(
                        helper_name,
                        /*is_top_level=*/false,
                        /*is_method=*/false,
                        known_types_,
                        known_functions_,
                        known_enums_,
                        module_out_,
                        synthetic_counter_,
                        diagnostics_
                    );
                    module_out_.functions[helper_name] = sub.compile_lambda(e, captures, expr.span);

                    for (const auto& cap : captures) {
                        emit_get_local(cap.parent_slot, expr.span);
                    }
                    const std::uint16_t fn_idx = add_string_const(helper_name);
                    chunk().emit_op(OpCode::MakeClosure, expr.span);
                    chunk().emit_u16(fn_idx, expr.span);
                    chunk().emit_u8(static_cast<std::uint8_t>(captures.size()), expr.span);
                },
            },
            expr.node
        );
    }

    CompiledFunction fn_;
    bool is_top_level_ = false;
    bool is_method_ = false;
    const std::unordered_set<std::string>& known_types_;
    const std::unordered_set<std::string>& known_functions_;
    const EnumTagMap& known_enums_;
    CompiledModule& module_out_;
    std::size_t& synthetic_counter_;
    DiagnosticEngine& diagnostics_;
    std::vector<std::unordered_map<std::string, std::uint16_t>> scopes_;
    std::vector<bool> scope_has_defer_;
    std::vector<LoopContext> loops_;
    std::uint16_t next_local_slot_ = 0;
};

} // namespace

std::expected<CompiledModule, std::string> BytecodeCompiler::compile(
    const SourceFile& source,
    const Program& program,
    DiagnosticEngine& diagnostics
) {
    const std::size_t errors_before = diagnostics.error_count();

    CompiledModule mod;
    mod.name = std::string(source.name());
    std::size_t synthetic_counter = 0;

    std::unordered_set<std::string> known_types;
    std::unordered_set<std::string> known_functions;
    EnumTagMap known_enums;
    for (const auto& stmt : program.statements) {
        if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            known_types.insert(tdecl->name);
        } else if (const auto* fdecl = std::get_if<FuncDeclStmt>(&stmt->node)) {
            if (!fdecl->type_params.empty()) continue;
            known_functions.insert(fdecl->name);
        } else if (const auto* edecl = std::get_if<EnumDeclStmt>(&stmt->node)) {
            auto& vmap = known_enums[edecl->name];
            for (std::size_t i = 0; i < edecl->variants.size(); ++i) {
                vmap[edecl->variants[i]] = static_cast<std::uint16_t>(i);
            }
        }
    }

    for (const auto& stmt : program.statements) {
        if (const auto* tdecl = std::get_if<TypeDeclStmt>(&stmt->node)) {
            if (!tdecl->type_params.empty()) continue;
            CompiledType ctype;
            ctype.kind = tdecl->kind;
            ctype.name = tdecl->name;

            for (const auto& f : tdecl->fields) {
                CompiledField cf;
                cf.name = f.name;
                cf.type_name = f.type.name;
                cf.is_mutable = f.is_mutable;
                cf.attributes = f.attributes;
                cf.export_meta = f.export_meta;
                if (f.default_value) {
                    FunctionCompiler def_fc(
                        std::format("{}.{}_default", tdecl->name, f.name),
                        false,
                        false,
                        known_types,
                        known_functions,
                        known_enums,
                        mod,
                        synthetic_counter,
                        diagnostics
                    );
                    cf.default_fn = def_fc.compile_single_expr(*f.default_value, f.type.name);
                }
                ctype.fields.push_back(std::move(cf));
            }

            for (const auto& sig : tdecl->signals) {
                CompiledSignal cs;
                cs.name = sig.name;
                for (const auto& p : sig.params) {
                    cs.param_types.push_back(p.type ? p.type->name : "");
                }
                ctype.signals.push_back(std::move(cs));
            }

            for (const auto& m : tdecl->methods) {
                FunctionCompiler mfc(
                    std::format("{}.{}", tdecl->name, m.name),
                    false,
                    true,
                    known_types,
                    known_functions,
                    known_enums,
                    mod,
                    synthetic_counter,
                    diagnostics
                );
                ctype.methods[m.name] = mfc.compile_func(m);
            }

            mod.types[tdecl->name] = std::move(ctype);
        } else if (const auto* fdecl = std::get_if<FuncDeclStmt>(&stmt->node)) {
            if (!fdecl->type_params.empty()) continue;
            FunctionCompiler fc(
                fdecl->name,
                false,
                false,
                known_types,
                known_functions,
                known_enums,
                mod,
                synthetic_counter,
                diagnostics
            );
            mod.functions[fdecl->name] = fc.compile_func(*fdecl);
        }
    }

    FunctionCompiler top_fc("<top_level>", true, false, known_types, known_functions, known_enums, mod, synthetic_counter, diagnostics);
    mod.top_level = top_fc.compile_top_level(program);

    if (diagnostics.error_count() > errors_before) {
        return std::unexpected("bytecode compilation failed");
    }
    return mod;
}

} // namespace nox
