#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "nox/source.hpp"
#include "nox/token.hpp"

namespace nox {

struct Expr;
struct Stmt;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

/// Type annotation syntax (e.g. `int`, `Vec3`, `[int]`, `List<int>`, `Map<string, int>`, `[string]int`, `Enemy?`).
struct TypeExpr {
    std::string name;
    bool is_list = false;
    bool is_map = false;
    bool is_func = false;
    bool is_weak = false;
    std::string key_type;     // populated when is_map == true
    std::string element_type; // populated when is_list / is_map / is_weak
    std::string generic_base{};                        // populated for user generics like `Pair<int, string>`
    std::vector<TypeExpr> type_args{};                 // populated for user generics
    std::vector<TypeExpr> param_types{};               // populated when is_func == true
    std::shared_ptr<TypeExpr> func_return_type = nullptr; // populated when is_func == true
    bool optional = false;
    SourceSpan span{};
};

struct IntLiteralExpr {
    std::int64_t value = 0;
};

struct FloatLiteralExpr {
    double value = 0.0;
};

struct BoolLiteralExpr {
    bool value = false;
};

struct NoneLiteralExpr {};

struct StringLiteralExpr {
    std::string value;
};

/// Verse-style interpolated string: `"HP: {self.health:.1}/{max_hp}"`
struct InterpolatedStringExpr {
    std::vector<ExprPtr> parts;
    std::vector<std::string> formats{}; // parallel optional format specifiers (e.g. ".1", "04", "x")
};

struct ListLiteralExpr {
    std::vector<ExprPtr> elements;
};

/// Verse-style map literal: `map { "Apples" => 5, "Bananas" => 10 }`
struct MapLiteralExpr {
    std::vector<std::pair<ExprPtr, ExprPtr>> entries;
};

struct RangeExpr {
    ExprPtr start;
    ExprPtr end; // exclusive: `0..5` -> 0, 1, 2, 3, 4
};

struct IdentifierExpr {
    std::string name;
};

struct SelfExpr {};

struct MemberExpr {
    ExprPtr object;
    std::string member;
};

/// Safe optional member access (`obj?.field` -> `FieldType?`).
struct SafeMemberExpr {
    ExprPtr object;
    std::string member;
};

/// Null/failure coalescing (`lhs ?? rhs` -> unwraps `T?` or catches `<decides>` failure).
struct CoalesceExpr {
    ExprPtr left;
    ExprPtr right;
};

struct IndexExpr {
    ExprPtr object;
    ExprPtr index;
};

struct EnumVariantExpr {
    std::string enum_name;
    std::string variant_name;
};

struct UnaryExpr {
    TokenKind op = TokenKind::Minus;
    ExprPtr operand;
};

/// Postfix `?` operator (Verse-inspired failable check / propagation inside `<decides>`).
struct TryExpr {
    ExprPtr operand;
};

struct BinaryExpr {
    TokenKind op = TokenKind::Plus;
    ExprPtr left;
    ExprPtr right;
};

struct AssignExpr {
    ExprPtr target; // IdentifierExpr, MemberExpr, or IndexExpr
    TokenKind op = TokenKind::Equal; // =, +=, -=, *=, /=
    ExprPtr value;
};

struct CallExpr {
    ExprPtr callee; // IdentifierExpr or MemberExpr (method / signal emit call)
    std::vector<ExprPtr> args;
    std::vector<TypeExpr> type_args{};
};

struct BlockExpr {
    std::vector<StmtPtr> statements;
    /// Optional trailing expression without `;` whose value becomes the block's result.
    ExprPtr tail_expr;
};

struct IfExpr {
    ExprPtr condition;
    BlockExpr then_branch;
    std::optional<ExprPtr> else_branch;
};

/// Verse/Rust-style failure-handling branch: `if let x = failable_call() { ... } else { ... }`
struct IfLetExpr {
    std::string binding_name;
    ExprPtr failable_expr;
    BlockExpr then_branch;
    std::optional<ExprPtr> else_branch;
};

struct MatchArm {
    /// Pattern expression to compare against subject; std::nullopt means wildcard `_`.
    std::optional<ExprPtr> pattern;
    /// Optional destructuring binding names for tagged-union enum patterns (`Damage::Crit(dmg, msg)`).
    std::vector<std::string> bindings{};
    ExprPtr body;
    SourceSpan span{};
};

struct MatchExpr {
    ExprPtr subject;
    std::vector<MatchArm> arms;
};

/// Suspend the current fiber until a signal fires (e.g. `await hero.on_damaged`).
struct AwaitExpr {
    ExprPtr signal_expr;
};

/// Launch a `<suspends>` call or block as a concurrent fiber (`spawn` = detached, `branch` = scoped to enclosing frame).
struct SpawnExpr {
    ExprPtr body;
    bool is_branch = false;
};

enum class ConcurrencyKind {
    Race,
    Sync,
    Rush,
};

struct ConcurrencyExpr {
    ConcurrencyKind kind = ConcurrencyKind::Race;
    std::vector<StmtPtr> branches;
};

struct Param {
    std::string name;
    std::optional<TypeExpr> type;
    ExprPtr default_value; // optional default argument: `func foo(x: int = 1)`
    SourceSpan span{};
};

/// First-class lambda / closure expression: `(x: int) => x * 2` or `(a: int) => { ... }`.
struct LambdaExpr {
    std::vector<Param> params;
    std::optional<TypeExpr> return_type;
    ExprPtr body;
};

struct Expr {
    using Node = std::variant<
        IntLiteralExpr,
        FloatLiteralExpr,
        BoolLiteralExpr,
        NoneLiteralExpr,
        StringLiteralExpr,
        InterpolatedStringExpr,
        ListLiteralExpr,
        MapLiteralExpr,
        RangeExpr,
        IdentifierExpr,
        SelfExpr,
        MemberExpr,
        SafeMemberExpr,
        CoalesceExpr,
        IndexExpr,
        EnumVariantExpr,
        UnaryExpr,
        TryExpr,
        BinaryExpr,
        AssignExpr,
        CallExpr,
        BlockExpr,
        IfExpr,
        IfLetExpr,
        MatchExpr,
        AwaitExpr,
        SpawnExpr,
        ConcurrencyExpr,
        LambdaExpr
    >;

    SourceSpan span{};
    Node node;
};

struct ImportStmt {
    std::string module_path; // e.g. "math_utils" or "lib/vec.noxl"
};

struct VarDeclStmt {
    bool is_mutable = false; // false = `let`, true = `var`
    std::string name;
    std::optional<TypeExpr> type;
    ExprPtr initializer;
};

struct FuncDeclStmt {
    std::vector<std::string> attributes;
    std::string name;
    std::vector<std::string> type_params{}; // e.g. `<T, U>` for generic functions
    std::unordered_map<std::string, std::string> type_constraints{}; // e.g. `T -> Damageable`
    std::vector<Param> params;
    std::vector<std::string> effects; // e.g. <decides>, <suspends>, <transacts>
    std::optional<TypeExpr> return_type;
    BlockExpr body;
    SourceSpan span{};
};

struct FieldDecl {
    std::vector<std::string> attributes; // e.g. @export
    std::unordered_map<std::string, std::string> export_meta; // e.g. min, max, step, category
    bool is_mutable = true;
    std::string name;
    TypeExpr type;
    ExprPtr default_value;
    SourceSpan span{};
};

struct SignalDecl {
    std::string name;
    std::vector<Param> params;
    SourceSpan span{};
};

enum class TypeDeclKind {
    Struct,
    Class,
    Component,
};

struct InterfaceMethodSig {
    std::string name;
    std::vector<Param> params;
    std::vector<std::string> effects;
    std::optional<TypeExpr> return_type;
    SourceSpan span{};
};

struct InterfaceDeclStmt {
    std::string name;
    std::vector<InterfaceMethodSig> methods;
};

struct TypeDeclStmt {
    std::vector<std::string> attributes;
    TypeDeclKind kind = TypeDeclKind::Struct;
    std::string name;
    std::vector<std::string> type_params{}; // e.g. `<T>` for `struct Box<T>` / `class Pool<T>`
    std::unordered_map<std::string, std::string> type_constraints{}; // e.g. `T -> Damageable`
    std::vector<std::string> interfaces; // Implemented interfaces (`class Hero : Damageable`)
    std::vector<FieldDecl> fields;
    std::vector<SignalDecl> signals;
    std::vector<FuncDeclStmt> methods;
};

struct EnumDeclStmt {
    std::string name;
    std::vector<std::string> variants;
    /// Optional payload field types per variant (empty for unit variants).
    std::unordered_map<std::string, std::vector<TypeExpr>> variant_payloads{};
};

struct ReturnStmt {
    ExprPtr value;
};

struct WhileStmt {
    ExprPtr condition;
    BlockExpr body;
};

struct LoopStmt {
    BlockExpr body;
};

struct ForStmt {
    std::string var_name;
    ExprPtr iterable; // RangeExpr or List expression
    BlockExpr body;
};

struct BreakStmt {};
struct ContinueStmt {};

/// Cleanup statement executed in LIFO order when the enclosing scope exits (or on `<decides>` failure / `race` cancel).
struct DeferStmt {
    BlockExpr body;
};

struct ExprStmt {
    ExprPtr expr;
    bool has_semicolon = false;
};

struct Stmt {
    using Node = std::variant<
        ImportStmt,
        VarDeclStmt,
        FuncDeclStmt,
        TypeDeclStmt,
        InterfaceDeclStmt,
        EnumDeclStmt,
        ReturnStmt,
        WhileStmt,
        LoopStmt,
        ForStmt,
        BreakStmt,
        ContinueStmt,
        DeferStmt,
        ExprStmt
    >;

    SourceSpan span{};
    Node node;
};

struct Program {
    std::vector<StmtPtr> statements;
};

/// Render a human-readable indented tree dump of the AST (for `noxlang ast` & debugging).
[[nodiscard]] std::string dump_ast(const Program& program);

} // namespace nox
