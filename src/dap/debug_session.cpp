#include "nox/debug_session.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

#include "nox/ast.hpp"
#include "nox/lexer.hpp"
#include "nox/parser.hpp"
#include "nox/source.hpp"

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

constexpr int kNestedRefBase = 100000;

bool is_truthy(const VMValue& v) noexcept {
    if (v.is_bool()) return v.as_bool();
    if (v.is_int()) return v.as_int() != 0;
    if (v.is_float()) return v.as_float_raw() != 0.0;
    if (v.is_void() || v.is_none()) return false;
    return true;
}

/// Pure, read-only expression evaluator against a paused DebugState (locals + globals).
/// Never mutates VM or GC state; allocates temporary ObjString values into a transient scratch pool if needed.
class WatchEvaluator {
public:
    WatchEvaluator(const DebugState& state, std::size_t frame_index)
        : state_(state),
          frame_index_(std::min(frame_index, state.frames.empty() ? 0 : state.frames.size() - 1)) {}

    std::expected<VMValue, std::string> eval(const Expr& expr) {
        return std::visit(
            Overloaded{
                [&](const IntLiteralExpr& e) -> std::expected<VMValue, std::string> {
                    return VMValue::make_int(e.value);
                },
                [&](const FloatLiteralExpr& e) -> std::expected<VMValue, std::string> {
                    return VMValue::make_float(e.value);
                },
                [&](const BoolLiteralExpr& e) -> std::expected<VMValue, std::string> {
                    return VMValue::make_bool(e.value);
                },
                [&](const NoneLiteralExpr&) -> std::expected<VMValue, std::string> {
                    return VMValue::make_none();
                },
                [&](const StringLiteralExpr& e) -> std::expected<VMValue, std::string> {
                    return make_temp_string(e.value);
                },
                [&](const IdentifierExpr& e) -> std::expected<VMValue, std::string> {
                    return lookup_ident(e.name);
                },
                [&](const SelfExpr&) -> std::expected<VMValue, std::string> {
                    return lookup_ident("self");
                },
                [&](const CoalesceExpr& e) -> std::expected<VMValue, std::string> {
                    auto lhs = eval(*e.left);
                    if (!lhs) return lhs;
                    if (!lhs->is_none() && !lhs->is_void()) return *lhs;
                    return eval(*e.right);
                },
                [&](const UnaryExpr& e) -> std::expected<VMValue, std::string> {
                    auto v = eval(*e.operand);
                    if (!v) return v;
                    if (e.op == TokenKind::Minus) {
                        if (v->is_int()) return VMValue::make_int(-v->as_int());
                        if (v->is_float()) return VMValue::make_float(-v->as_float_raw());
                        return std::unexpected("cannot negate non-numeric value");
                    }
                    if (e.op == TokenKind::Bang) {
                        return VMValue::make_bool(!is_truthy(*v));
                    }
                    return std::unexpected("unsupported unary operator in watch expression");
                },
                [&](const BinaryExpr& e) -> std::expected<VMValue, std::string> {
                    if (e.op == TokenKind::AmpAmp) {
                        auto lhs = eval(*e.left);
                        if (!lhs) return lhs;
                        if (!is_truthy(*lhs)) return VMValue::make_bool(false);
                        auto rhs = eval(*e.right);
                        if (!rhs) return rhs;
                        return VMValue::make_bool(is_truthy(*rhs));
                    }
                    if (e.op == TokenKind::PipePipe) {
                        auto lhs = eval(*e.left);
                        if (!lhs) return lhs;
                        if (is_truthy(*lhs)) return VMValue::make_bool(true);
                        auto rhs = eval(*e.right);
                        if (!rhs) return rhs;
                        return VMValue::make_bool(is_truthy(*rhs));
                    }

                    auto lhs = eval(*e.left);
                    if (!lhs) return lhs;
                    auto rhs = eval(*e.right);
                    if (!rhs) return rhs;

                    switch (e.op) {
                        case TokenKind::EqualEqual:
                            return VMValue::make_bool(vm_values_equal(*lhs, *rhs));
                        case TokenKind::BangEqual:
                            return VMValue::make_bool(!vm_values_equal(*lhs, *rhs));
                        case TokenKind::Plus:
                            if (lhs->is_string() && rhs->is_string()) {
                                return make_temp_string(
                                    static_cast<const ObjString*>(lhs->as_obj())->value +
                                    static_cast<const ObjString*>(rhs->as_obj())->value
                                );
                            }
                            if (lhs->is_int() && rhs->is_int()) return VMValue::make_int(lhs->as_int() + rhs->as_int());
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_float(lhs->as_double() + rhs->as_double());
                            return std::unexpected("invalid operands for `+`");
                        case TokenKind::Minus:
                            if (lhs->is_int() && rhs->is_int()) return VMValue::make_int(lhs->as_int() - rhs->as_int());
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_float(lhs->as_double() - rhs->as_double());
                            return std::unexpected("invalid operands for `-`");
                        case TokenKind::Star:
                            if (lhs->is_int() && rhs->is_int()) return VMValue::make_int(lhs->as_int() * rhs->as_int());
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_float(lhs->as_double() * rhs->as_double());
                            return std::unexpected("invalid operands for `*`");
                        case TokenKind::Slash:
                            if (lhs->is_int() && rhs->is_int()) {
                                if (rhs->as_int() == 0) return std::unexpected("division by zero");
                                return VMValue::make_int(lhs->as_int() / rhs->as_int());
                            }
                            if (lhs->is_number() && rhs->is_number()) {
                                return VMValue::make_float(lhs->as_double() / rhs->as_double());
                            }
                            return std::unexpected("invalid operands for `/`");
                        case TokenKind::Percent:
                            if (lhs->is_int() && rhs->is_int()) {
                                if (rhs->as_int() == 0) return std::unexpected("modulo by zero");
                                return VMValue::make_int(lhs->as_int() % rhs->as_int());
                            }
                            return std::unexpected("invalid operands for `%`");
                        case TokenKind::Less:
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_bool(lhs->as_double() < rhs->as_double());
                            return std::unexpected("invalid operands for `<`");
                        case TokenKind::LessEqual:
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_bool(lhs->as_double() <= rhs->as_double());
                            return std::unexpected("invalid operands for `<=`");
                        case TokenKind::Greater:
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_bool(lhs->as_double() > rhs->as_double());
                            return std::unexpected("invalid operands for `>`");
                        case TokenKind::GreaterEqual:
                            if (lhs->is_number() && rhs->is_number()) return VMValue::make_bool(lhs->as_double() >= rhs->as_double());
                            return std::unexpected("invalid operands for `>=`");
                        default:
                            return std::unexpected("unsupported operator in watch expression");
                    }
                },
                [&](const MemberExpr& e) -> std::expected<VMValue, std::string> {
                    return eval_member(*e.object, e.member, false);
                },
                [&](const SafeMemberExpr& e) -> std::expected<VMValue, std::string> {
                    return eval_member(*e.object, e.member, true);
                },
                [&](const IndexExpr& e) -> std::expected<VMValue, std::string> {
                    auto obj = eval(*e.object);
                    if (!obj) return obj;
                    auto idx = eval(*e.index);
                    if (!idx) return idx;
                    if (obj->is_list() && idx->is_int()) {
                        const auto* list = static_cast<const ObjList*>(obj->as_obj());
                        const std::int64_t i = idx->as_int();
                        if (i < 0 || static_cast<std::size_t>(i) >= list->elements.size()) {
                            return std::unexpected("list index out of bounds");
                        }
                        return list->elements[static_cast<std::size_t>(i)];
                    }
                    if (obj->is_map()) {
                        const auto* map = static_cast<const ObjMap*>(obj->as_obj());
                        if (const VMValue* found = map->entries.find_ptr(*idx)) return *found;
                        return VMValue::make_none();
                    }
                    return std::unexpected("unsupported index target in watch expression");
                },
                [&](const CallExpr& e) -> std::expected<VMValue, std::string> {
                    if (const auto* id = std::get_if<IdentifierExpr>(&e.callee->node)) {
                        if (id->name == "len" && e.args.size() == 1) {
                            auto arg = eval(*e.args[0]);
                            if (!arg) return arg;
                            if (arg->is_string()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjString*>(arg->as_obj())->value.size()));
                            if (arg->is_list()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjList*>(arg->as_obj())->elements.size()));
                            if (arg->is_map()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjMap*>(arg->as_obj())->entries.size()));
                            return std::unexpected("`len()` expects string, list, or map");
                        }
                        if (id->name == "abs" && e.args.size() == 1) {
                            auto arg = eval(*e.args[0]);
                            if (!arg) return arg;
                            if (arg->is_int()) return VMValue::make_int(std::llabs(arg->as_int()));
                            if (arg->is_float()) return VMValue::make_float(std::fabs(arg->as_float_raw()));
                        }
                        if (id->name == "str" && e.args.size() == 1) {
                            auto arg = eval(*e.args[0]);
                            if (!arg) return arg;
                            return make_temp_string(arg->to_string());
                        }
                    } else if (const auto* mem = std::get_if<MemberExpr>(&e.callee->node)) {
                        auto obj = eval(*mem->object);
                        if (!obj) return obj;
                        if (mem->member == "len" && e.args.empty()) {
                            if (obj->is_string()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjString*>(obj->as_obj())->value.size()));
                            if (obj->is_list()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjList*>(obj->as_obj())->elements.size()));
                            if (obj->is_map()) return VMValue::make_int(static_cast<std::int64_t>(static_cast<const ObjMap*>(obj->as_obj())->entries.size()));
                        }
                        if (mem->member == "is_empty" && e.args.empty()) {
                            if (obj->is_string()) return VMValue::make_bool(static_cast<const ObjString*>(obj->as_obj())->value.empty());
                            if (obj->is_list()) return VMValue::make_bool(static_cast<const ObjList*>(obj->as_obj())->elements.empty());
                            if (obj->is_map()) return VMValue::make_bool(static_cast<const ObjMap*>(obj->as_obj())->entries.empty());
                        }
                        if (mem->member == "is_alive" && e.args.empty() && obj->is_weak()) {
                            return VMValue::make_bool(static_cast<const ObjWeak*>(obj->as_obj())->target != nullptr);
                        }
                        if (mem->member == "get" && e.args.empty() && obj->is_weak()) {
                            ObjHeader* tgt = static_cast<const ObjWeak*>(obj->as_obj())->target;
                            return tgt ? VMValue::make_obj(tgt) : VMValue::make_none();
                        }
                        if (mem->member == "has" && e.args.size() == 1 && obj->is_map()) {
                            auto k = eval(*e.args[0]);
                            if (!k) return k;
                            return VMValue::make_bool(static_cast<const ObjMap*>(obj->as_obj())->entries.contains(*k));
                        }
                        return std::unexpected(std::format("method `.{}()` is not supported in read-only watch expressions", mem->member));
                    }
                    return std::unexpected("only read-only calls (`len`, `abs`, `str`) are allowed in watch expressions");
                },
                [&](const auto&) -> std::expected<VMValue, std::string> {
                    return std::unexpected("unsupported expression in watch/condition evaluator");
                },
            },
            expr.node
        );
    }

    std::expected<VMValue, std::string> lookup_ident(const std::string& name) const {
        if (frame_index_ < state_.frames.size()) {
            for (const auto& lv : state_.frames[frame_index_].locals) {
                if (lv.name == name) return lv.raw;
            }
        }
        for (const auto& gv : state_.globals) {
            if (gv.name == name) return gv.raw;
        }
        return std::unexpected(std::format("unknown identifier `{}`", name));
    }

    std::expected<VMValue, std::string> eval_member(const Expr& object, const std::string& field, bool is_optional) {
        auto obj = eval(object);
        if (!obj) return obj;
        if (is_optional && (obj->is_none() || obj->is_void())) {
            return VMValue::make_none();
        }
        if (obj->is_struct() || obj->is_instance()) {
            const auto* sl = static_cast<const SlottedObject*>(obj->as_obj());
            if (auto f = sl->find_field(field)) return *f;
            return std::unexpected(std::format("type `{}` has no field `{}`", sl->type_name(), field));
        }
        return std::unexpected(std::format("cannot access field `.{}` on `{}`", field, obj->type_name()));
    }

    /// True if `v` points to a temporary string owned by this evaluator (must not outlive it).
    [[nodiscard]] bool is_temp_value(const VMValue& v) const noexcept {
        if (!v.is_obj()) return false;
        const ObjHeader* p = v.as_obj();
        for (const auto& s : temp_strings_) {
            if (static_cast<const ObjHeader*>(s.get()) == p) return true;
        }
        return false;
    }

private:
    VMValue make_temp_string(std::string s) {
        auto ptr = std::make_unique<ObjString>(std::move(s));
        ObjHeader* raw = ptr.get();
        temp_strings_.push_back(std::move(ptr));
        return VMValue::make_obj(raw);
    }

    const DebugState& state_;
    std::size_t frame_index_ = 0;
    std::vector<std::unique_ptr<ObjString>> temp_strings_;
};

} // namespace

bool is_expandable_debug_value(const VMValue& value) noexcept {
    if (!value.is_obj()) return false;
    const ObjHeader* obj = value.as_obj();
    switch (obj->kind) {
        case ObjKind::Struct:
        case ObjKind::Instance:
            return static_cast<const SlottedObject*>(obj)->slot_count > 0;
        case ObjKind::List:
            return !static_cast<const ObjList*>(obj)->elements.empty();
        case ObjKind::Map:
            return !static_cast<const ObjMap*>(obj)->entries.empty();
        case ObjKind::Enum:
            return !static_cast<const ObjEnum*>(obj)->payload.empty();
        case ObjKind::WeakRef:
            return true;
        default:
            return false;
    }
}

std::vector<DebugVariable> inspect_debug_children(const VMValue& value, std::size_t max_items) {
    std::vector<DebugVariable> out;
    if (!value.is_obj()) return out;

    const ObjHeader* obj = value.as_obj();
    switch (obj->kind) {
        case ObjKind::Struct:
        case ObjKind::Instance: {
            const auto* sl = static_cast<const SlottedObject*>(obj);
            if (!sl->layout) break;
            const std::size_t n = std::min<std::size_t>(sl->slot_count, sl->layout->field_names.size());
            out.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const VMValue& fv = sl->slot(i);
                out.push_back(DebugVariable{
                    .name = sl->layout->field_names[i],
                    .value = fv.to_string(),
                    .type = std::string(fv.type_name()),
                    .raw = fv,
                });
            }
            break;
        }
        case ObjKind::List: {
            const auto* list = static_cast<const ObjList*>(obj);
            const std::size_t n = std::min(list->elements.size(), max_items);
            out.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const VMValue& ev = list->elements[i];
                out.push_back(DebugVariable{
                    .name = std::format("[{}]", i),
                    .value = ev.to_string(),
                    .type = std::string(ev.type_name()),
                    .raw = ev,
                });
            }
            break;
        }
        case ObjKind::Map: {
            const auto* map = static_cast<const ObjMap*>(obj);
            std::size_t count = 0;
            map->entries.for_each([&](const VMValue& k, const VMValue& v) {
                if (count++ >= max_items) return;
                out.push_back(DebugVariable{
                    .name = k.to_string(),
                    .value = v.to_string(),
                    .type = std::string(v.type_name()),
                    .raw = v,
                });
            });
            std::sort(out.begin(), out.end(), [](const DebugVariable& a, const DebugVariable& b) {
                return a.name < b.name;
            });
            break;
        }
        case ObjKind::Enum: {
            const auto* en = static_cast<const ObjEnum*>(obj);
            for (std::size_t i = 0; i < en->payload.size(); ++i) {
                const VMValue& pv = en->payload[i];
                out.push_back(DebugVariable{
                    .name = std::format("_{}", i),
                    .value = pv.to_string(),
                    .type = std::string(pv.type_name()),
                    .raw = pv,
                });
            }
            break;
        }
        case ObjKind::WeakRef: {
            const auto* wk = static_cast<const ObjWeak*>(obj);
            const bool alive = (wk->target != nullptr);
            out.push_back(DebugVariable{
                .name = "alive",
                .value = alive ? "true" : "false",
                .type = "bool",
                .raw = VMValue::make_bool(alive),
            });
            if (alive) {
                const VMValue tgt = VMValue::make_obj(wk->target);
                out.push_back(DebugVariable{
                    .name = "target",
                    .value = tgt.to_string(),
                    .type = std::string(tgt.type_name()),
                    .raw = tgt,
                });
            }
            break;
        }
        default:
            break;
    }
    return out;
}

void DebugSession::set_breakpoints(std::vector<BreakpointSpec> specs) {
    breakpoints_.clear();
    for (auto& bp : specs) {
        if (bp.line > 0) {
            breakpoints_[bp.line] = BreakpointEntry{
                .condition = std::move(bp.condition),
                .hit_condition = std::move(bp.hit_condition),
                .log_message = std::move(bp.log_message),
                .hits = 0,
            };
        }
    }
}

void DebugSession::set_breakpoint(
    std::size_t line,
    std::string condition,
    std::string hit_condition,
    std::string log_message
) {
    if (line > 0) {
        breakpoints_[line] = BreakpointEntry{
            .condition = std::move(condition),
            .hit_condition = std::move(hit_condition),
            .log_message = std::move(log_message),
            .hits = 0,
        };
    }
}

void DebugSession::remove_breakpoint(std::size_t line) {
    breakpoints_.erase(line);
}

void DebugSession::clear_breakpoints() {
    breakpoints_.clear();
}

bool DebugSession::has_breakpoint(std::size_t line) const {
    return breakpoints_.contains(line);
}

void DebugSession::continue_exec() noexcept {
    mode_ = DebugRunMode::Continue;
    pause_requested_ = false;
}

void DebugSession::step_in() noexcept {
    mode_ = DebugRunMode::StepIn;
    pause_requested_ = false;
}

void DebugSession::step_over() noexcept {
    mode_ = DebugRunMode::StepOver;
    step_target_depth_ = current_state_ ? current_state_->frame_depth : 0;
    pause_requested_ = false;
}

void DebugSession::step_out() noexcept {
    mode_ = DebugRunMode::StepOut;
    const std::size_t cur = current_state_ ? current_state_->frame_depth : 0;
    step_target_depth_ = (cur > 0) ? (cur - 1) : 0;
    pause_requested_ = false;
}

void DebugSession::request_pause() noexcept {
    pause_requested_ = true;
}

void DebugSession::abort() noexcept {
    aborted_ = true;
}

void DebugSession::attach(VM& vm, PauseHandler on_pause) {
    pause_handler_ = std::move(on_pause);
    aborted_ = false;
    vm.set_debug_hook([this](const DebugState& state) -> bool {
        return on_vm_step(state);
    });
}

std::expected<DebugEvalResult, std::string> DebugSession::evaluate(
    std::string_view expr,
    std::size_t frame_index
) const {
    if (!current_state_) {
        return std::unexpected("debugger is not currently paused");
    }
    if (expr.empty()) {
        return std::unexpected("empty watch expression");
    }

    SourceFile src("<watch>", std::string(expr));
    DiagnosticEngine diag;
    Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        return std::unexpected("syntax error in watch expression");
    }
    Parser parser(src, tokens, diag);
    auto prog = parser.parse_program();
    if (diag.has_errors() || prog.statements.empty()) {
        return std::unexpected("invalid watch expression");
    }
    const auto* es = std::get_if<ExprStmt>(&prog.statements.front()->node);
    if (!es || !es->expr) {
        return std::unexpected("watch expression must be a value expression");
    }

    WatchEvaluator evaluator(*current_state_, frame_index);
    auto val = evaluator.eval(*es->expr);
    if (!val) return std::unexpected(val.error());

    DebugEvalResult res;
    res.value = val->to_string();
    res.type = std::string(val->type_name());
    res.raw = evaluator.is_temp_value(*val) ? VMValue{} : *val;
    return res;
}

int DebugSession::register_value_ref(const VMValue& val) {
    if (!is_expandable_debug_value(val)) return 0;
    const int id = kNestedRefBase + static_cast<int>(expanded_refs_.size());
    expanded_refs_.push_back(val);
    return id;
}

std::vector<DebugVariable> DebugSession::children_for_ref(int ref) const {
    if (ref < kNestedRefBase) return {};
    const std::size_t idx = static_cast<std::size_t>(ref - kNestedRefBase);
    if (idx >= expanded_refs_.size()) return {};
    return inspect_debug_children(expanded_refs_[idx]);
}

bool DebugSession::evaluate_condition(std::string_view condition, const DebugState& state) const {
    if (condition.empty()) return true;
    const DebugState* prev = current_state_;
    const_cast<DebugSession*>(this)->current_state_ = &state;

    SourceFile src("<cond>", std::string(condition));
    DiagnosticEngine diag;
    Lexer lexer(src, diag);
    auto tokens = lexer.tokenize();
    bool result = false;
    if (!diag.has_errors()) {
        Parser parser(src, tokens, diag);
        auto prog = parser.parse_program();
        if (!diag.has_errors() && !prog.statements.empty()) {
            if (const auto* es = std::get_if<ExprStmt>(&prog.statements.front()->node); es && es->expr) {
                WatchEvaluator eval(state, 0);
                if (auto v = eval.eval(*es->expr)) {
                    result = is_truthy(*v);
                }
            }
        }
    }

    const_cast<DebugSession*>(this)->current_state_ = prev;
    return result;
}

bool DebugSession::matches_hit_condition(std::string_view hit_cond, std::size_t hit_count) const noexcept {
    while (!hit_cond.empty() && hit_cond.front() == ' ') hit_cond.remove_prefix(1);
    while (!hit_cond.empty() && hit_cond.back() == ' ') hit_cond.remove_suffix(1);
    if (hit_cond.empty()) return true;

    enum class Op { Eq, Ge, Gt, Mod };
    Op op = Op::Eq;
    if (hit_cond.starts_with(">=")) { op = Op::Ge; hit_cond.remove_prefix(2); }
    else if (hit_cond.starts_with("==")) { op = Op::Eq; hit_cond.remove_prefix(2); }
    else if (hit_cond.starts_with(">")) { op = Op::Gt; hit_cond.remove_prefix(1); }
    else if (hit_cond.starts_with("%")) { op = Op::Mod; hit_cond.remove_prefix(1); }
    while (!hit_cond.empty() && hit_cond.front() == ' ') hit_cond.remove_prefix(1);

    std::size_t n = 0;
    if (hit_cond.empty()) return true;
    for (char c : hit_cond) {
        if (c < '0' || c > '9') return true;
        n = n * 10 + static_cast<std::size_t>(c - '0');
    }
    if (n == 0) return true;
    switch (op) {
        case Op::Eq:  return hit_count == n;
        case Op::Ge:  return hit_count >= n;
        case Op::Gt:  return hit_count > n;
        case Op::Mod: return (hit_count % n) == 0;
    }
    return true;
}

std::string DebugSession::format_log_message(std::string_view tmpl, const DebugState& state) const {
    const DebugState* prev = current_state_;
    const_cast<DebugSession*>(this)->current_state_ = &state;

    std::string out;
    out.reserve(tmpl.size() + 16);
    std::size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl[i] == '{') {
            const std::size_t close = tmpl.find('}', i + 1);
            if (close != std::string_view::npos) {
                const std::string_view expr = tmpl.substr(i + 1, close - i - 1);
                if (auto val = evaluate(expr, 0)) {
                    out += val->value;
                } else {
                    out += "{error: " + val.error() + "}";
                }
                i = close + 1;
                continue;
            }
        }
        out.push_back(tmpl[i++]);
    }

    const_cast<DebugSession*>(this)->current_state_ = prev;
    return out;
}

bool DebugSession::on_vm_step(const DebugState& state) {
    if (aborted_) return false;

    bool should_stop = false;
    std::string_view reason = "step";

    if (pause_requested_) {
        should_stop = true;
        reason = "pause";
        pause_requested_ = false;
    } else if (auto bp = breakpoints_.find(state.line); bp != breakpoints_.end()) {
        if (evaluate_condition(bp->second.condition, state)) {
            ++bp->second.hits;
            if (matches_hit_condition(bp->second.hit_condition, bp->second.hits)) {
                if (!bp->second.log_message.empty()) {
                    // Logpoint: interpolate `{expr}`, emit log, and continue WITHOUT pausing!
                    if (log_handler_) {
                        log_handler_(state.line, format_log_message(bp->second.log_message, state));
                    }
                } else {
                    should_stop = true;
                    reason = "breakpoint";
                }
            }
        }
    }

    if (!should_stop) {
        if (mode_ == DebugRunMode::StepIn) {
            should_stop = true;
            reason = "step";
        } else if (mode_ == DebugRunMode::StepOver && state.frame_depth <= step_target_depth_) {
            should_stop = true;
            reason = "step";
        } else if (mode_ == DebugRunMode::StepOut && state.frame_depth <= step_target_depth_) {
            should_stop = true;
            reason = "step";
        }
    }

    if (!should_stop) return true;

    current_state_ = &state;
    expanded_refs_.clear();
    if (pause_handler_) {
        pause_handler_(*this, state, reason);
    }
    current_state_ = nullptr;
    return !aborted_;
}

} // namespace nox
