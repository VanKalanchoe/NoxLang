#pragma once

#include <cstdint>
#include <expected>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "nox/ast.hpp"
#include "nox/source.hpp"

namespace nox {

struct Value;

/// Heap-allocated instance for `class` and `component` (reference semantics).
struct ClassInstance {
    std::string type_name;
    std::vector<std::string> field_order;
    std::unordered_map<std::string, Value> fields;
};

/// Deep-copied instance for `struct` (value semantics).
struct StructInstance {
    std::string type_name;
    std::vector<std::string> field_order;
    std::unordered_map<std::string, Value> fields;
};

/// Small deep-copying wrapper so `StructInstance` inside `std::variant` always has value semantics.
class StructBox {
public:
    explicit StructBox(StructInstance inst);
    StructBox(const StructBox& other);
    StructBox& operator=(const StructBox& other);
    StructBox(StructBox&&) noexcept = default;
    StructBox& operator=(StructBox&&) noexcept = default;
    ~StructBox() = default;

    [[nodiscard]] StructInstance& get() noexcept { return *ptr_; }
    [[nodiscard]] const StructInstance& get() const noexcept { return *ptr_; }
    [[nodiscard]] StructInstance* operator->() noexcept { return ptr_.get(); }
    [[nodiscard]] const StructInstance* operator->() const noexcept { return ptr_.get(); }

    [[nodiscard]] bool operator==(const StructBox& other) const noexcept;

private:
    std::unique_ptr<StructInstance> ptr_;
};

/// Runtime value in the Phase 1 tree-walk interpreter.
struct Value {
    using Storage = std::variant<
        std::monostate,                 // void / unit
        std::int64_t,                   // int
        double,                         // float
        bool,                           // bool
        std::string,                    // string
        StructBox,                      // struct (value type)
        std::shared_ptr<ClassInstance>  // class / component (reference type)
    >;

    Storage data = std::monostate{};

    [[nodiscard]] bool is_void() const noexcept { return std::holds_alternative<std::monostate>(data); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] bool is_float() const noexcept { return std::holds_alternative<double>(data); }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || is_float(); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool is_struct() const noexcept { return std::holds_alternative<StructBox>(data); }
    [[nodiscard]] bool is_class() const noexcept { return std::holds_alternative<std::shared_ptr<ClassInstance>>(data); }

    [[nodiscard]] double as_double() const noexcept;
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] std::string_view type_name() const noexcept;

    [[nodiscard]] bool operator==(const Value& other) const noexcept;
};

struct VariableSlot {
    Value value;
    bool is_mutable = false;
};

class Environment {
public:
    explicit Environment(std::shared_ptr<Environment> parent = nullptr);

    bool define(const std::string& name, Value value, bool is_mutable);
    [[nodiscard]] VariableSlot* lookup(const std::string& name);

private:
    std::shared_ptr<Environment> parent_;
    std::unordered_map<std::string, VariableSlot> slots_;
};

/// Tree-Walk Interpreter for running `.noxl` scripts and powering the interactive REPL.
class Evaluator {
public:
    explicit Evaluator(std::ostream& out = std::cout);

    /// Execute a parsed program. If `invoke_main` is true and a top-level `func main()`
    /// exists, it is called automatically after top-level statements finish.
    [[nodiscard]] std::expected<Value, std::string> execute(
        const SourceFile& source,
        const Program& program,
        DiagnosticEngine& diagnostics,
        bool invoke_main = true
    );

    /// Execute a shared-owned program and retain its AST so functions/types remain callable
    /// across multiple REPL inputs.
    [[nodiscard]] std::expected<Value, std::string> execute_owned(
        const SourceFile& source,
        std::shared_ptr<const Program> program,
        DiagnosticEngine& diagnostics,
        bool invoke_main = false
    );

private:
    struct UserFunction {
        const FuncDeclStmt* decl = nullptr;
        std::shared_ptr<Environment> closure;
    };

    struct RuntimeTypeDef {
        const TypeDeclStmt* decl = nullptr;
        std::unordered_map<std::string, const FuncDeclStmt*> methods;
    };

    Value eval_block(const BlockExpr& block, std::shared_ptr<Environment> env);
    void eval_stmt(const Stmt& stmt, std::shared_ptr<Environment> env);
    Value eval_expr(const Expr& expr, std::shared_ptr<Environment> env);
    Value* resolve_lvalue_slot(const Expr& target, std::shared_ptr<Environment> env, SourceSpan assign_span);

    Value construct_type(const RuntimeTypeDef& rtype, const std::vector<Value>& args, SourceSpan call_span);
    Value call_function(const std::string& name, const std::vector<Value>& args, SourceSpan call_span);
    Value call_method(Value receiver, const std::string& method_name, const std::vector<Value>& args, SourceSpan call_span);
    Value invoke_func_decl(const FuncDeclStmt& decl, std::shared_ptr<Environment> closure, const Value* self_val, const std::vector<Value>& args, SourceSpan call_span);

    [[noreturn]] void runtime_error(SourceSpan span, std::string message, std::string hint = {});

    std::ostream& out_;
    std::shared_ptr<Environment> globals_;
    std::unordered_map<std::string, UserFunction> functions_;
    std::unordered_map<std::string, RuntimeTypeDef> types_;
    std::vector<std::shared_ptr<const Program>> owned_programs_;

    const SourceFile* active_source_ = nullptr;
    DiagnosticEngine* active_diagnostics_ = nullptr;
    int call_depth_ = 0;
};

} // namespace nox
