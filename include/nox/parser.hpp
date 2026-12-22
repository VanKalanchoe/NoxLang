#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nox/ast.hpp"
#include "nox/source.hpp"
#include "nox/token.hpp"

namespace nox {

/// Recursive-descent + Pratt expression parser turning a Token stream into a NoxLang AST.
class Parser {
public:
    Parser(const SourceFile& source, std::span<const Token> tokens, DiagnosticEngine& diagnostics);

    [[nodiscard]] Program parse_program();

private:
    [[nodiscard]] bool is_at_end() const noexcept;
    [[nodiscard]] const Token& peek(std::size_t lookahead = 0) const noexcept;
    [[nodiscard]] const Token& previous() const noexcept;
    const Token& advance() noexcept;
    [[nodiscard]] bool check(TokenKind kind) const noexcept;
    bool match(TokenKind kind) noexcept;
    bool expect(TokenKind kind, std::string_view message);

    [[nodiscard]] bool same_line_as_previous() const noexcept;
    void synchronize();

    // Attributes & Declarations
    [[nodiscard]] std::vector<std::string> parse_attributes(std::unordered_map<std::string, std::string>* out_meta = nullptr);
    [[nodiscard]] StmtPtr parse_statement();
    [[nodiscard]] StmtPtr parse_import_stmt();
    [[nodiscard]] StmtPtr parse_interface_decl();
    [[nodiscard]] StmtPtr parse_enum_decl();
    [[nodiscard]] StmtPtr parse_for_stmt();
    [[nodiscard]] StmtPtr parse_var_decl(bool is_mutable);
    [[nodiscard]] std::optional<FuncDeclStmt> parse_func_decl_raw(std::vector<std::string> attributes);
    [[nodiscard]] std::optional<FuncDeclStmt> parse_operator_decl_raw(std::vector<std::string> attributes);
    [[nodiscard]] StmtPtr parse_func_decl(std::vector<std::string> attributes);
    [[nodiscard]] StmtPtr parse_type_decl(TypeDeclKind kind, std::vector<std::string> attributes);
    [[nodiscard]] std::optional<FieldDecl> parse_field_decl(
        TypeDeclKind owner_kind,
        std::vector<std::string> attributes,
        std::unordered_map<std::string, std::string> export_meta = {}
    );
    [[nodiscard]] std::optional<SignalDecl> parse_signal_decl();
    [[nodiscard]] StmtPtr parse_return_stmt();
    [[nodiscard]] StmtPtr parse_while_stmt();
    [[nodiscard]] StmtPtr parse_loop_stmt();
    [[nodiscard]] StmtPtr parse_break_stmt();
    [[nodiscard]] StmtPtr parse_continue_stmt();
    [[nodiscard]] StmtPtr parse_defer_stmt();
    [[nodiscard]] StmtPtr parse_expr_stmt();

    // Types & Blocks
    [[nodiscard]] std::optional<TypeExpr> parse_type_expr();
    [[nodiscard]] std::optional<BlockExpr> parse_block();

    // Expressions (Pratt precedence climbing)
    [[nodiscard]] ExprPtr parse_expression();
    [[nodiscard]] ExprPtr parse_assignment();
    [[nodiscard]] ExprPtr parse_precedence(int min_prec);
    [[nodiscard]] ExprPtr parse_unary();
    [[nodiscard]] ExprPtr parse_postfix();
    [[nodiscard]] ExprPtr parse_primary();
    [[nodiscard]] ExprPtr parse_if_expr();
    [[nodiscard]] ExprPtr parse_match_expr();
    [[nodiscard]] ExprPtr parse_interpolated_string(const Token& tok);
    [[nodiscard]] ExprPtr parse_concurrency_expr(ConcurrencyKind kind);

    const SourceFile& source_;
    std::span<const Token> tokens_;
    DiagnosticEngine& diagnostics_;
    std::size_t current_ = 0;
};

} // namespace nox
