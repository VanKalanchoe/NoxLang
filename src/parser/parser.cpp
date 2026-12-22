#include "nox/parser.hpp"
#include "nox/monomorph.hpp"
#include "nox/lexer.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <format>
#include <string>
#include <utility>

namespace nox {

namespace {

int binary_precedence(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::PipePipe: return 2;
        case TokenKind::AmpAmp: return 3;
        case TokenKind::EqualEqual:
        case TokenKind::BangEqual: return 4;
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual: return 5;
        case TokenKind::Plus:
        case TokenKind::Minus: return 6;
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent: return 7;
        default: return 0;
    }
}

bool is_assignment_op(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::Equal:
        case TokenKind::PlusEqual:
        case TokenKind::MinusEqual:
        case TokenKind::StarEqual:
        case TokenKind::SlashEqual:
            return true;
        default:
            return false;
    }
}

SourceSpan merge_spans(SourceSpan a, SourceSpan b) noexcept {
    const std::size_t start = std::min(a.start, b.start);
    const std::size_t end = std::max(a.end(), b.end());
    return SourceSpan{start, end - start};
}

std::string strip_underscores(std::string_view raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (char ch : raw) {
        if (ch != '_') {
            clean.push_back(ch);
        }
    }
    return clean;
}

std::optional<std::int64_t> parse_int_literal(std::string_view lexeme) {
    std::string clean = strip_underscores(lexeme);
    int base = 10;
    std::string_view digits = clean;

    if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
        base = 16;
        digits.remove_prefix(2);
    } else if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'b' || digits[1] == 'B')) {
        base = 2;
        digits.remove_prefix(2);
    }

    std::int64_t value = 0;
    const char* begin = digits.data();
    const char* end = digits.data() + digits.size();
    auto [ptr, ec] = std::from_chars(begin, end, value, base);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<double> parse_float_literal(std::string_view lexeme) {
    std::string clean = strip_underscores(lexeme);
    char* end_ptr = nullptr;
    const double value = std::strtod(clean.c_str(), &end_ptr);
    if (end_ptr != clean.c_str() + clean.size()) {
        return std::nullopt;
    }
    return value;
}

} // namespace

Parser::Parser(const SourceFile& source, std::span<const Token> tokens, DiagnosticEngine& diagnostics)
    : source_(source), tokens_(tokens), diagnostics_(diagnostics) {}

bool Parser::is_at_end() const noexcept {
    return peek().kind == TokenKind::EndOfFile;
}

const Token& Parser::peek(std::size_t lookahead) const noexcept {
    const std::size_t idx = current_ + lookahead;
    if (idx >= tokens_.size()) {
        return tokens_.back();
    }
    return tokens_[idx];
}

const Token& Parser::previous() const noexcept {
    return tokens_[current_ > 0 ? current_ - 1 : 0];
}

const Token& Parser::advance() noexcept {
    if (!is_at_end()) {
        ++current_;
    }
    return previous();
}

bool Parser::check(TokenKind kind) const noexcept {
    return peek().kind == kind;
}

bool Parser::match(TokenKind kind) noexcept {
    if (!check(kind)) {
        return false;
    }
    advance();
    return true;
}

bool Parser::expect(TokenKind kind, std::string_view message) {
    if (check(kind)) {
        advance();
        return true;
    }
    diagnostics_.error(peek().span, std::string(message));
    return false;
}

bool Parser::same_line_as_previous() const noexcept {
    if (current_ == 0 || is_at_end()) {
        return false;
    }
    const auto prev_line = source_.locate(previous().span.end()).line;
    const auto curr_line = source_.locate(peek().span.start).line;
    return prev_line == curr_line;
}

void Parser::synchronize() {
    if (!is_at_end()) {
        advance();
    }
    while (!is_at_end()) {
        if (previous().kind == TokenKind::Semicolon || previous().kind == TokenKind::RBrace) {
            return;
        }
        switch (peek().kind) {
            case TokenKind::KwImport:
            case TokenKind::KwInterface:
            case TokenKind::KwEnum:
            case TokenKind::KwFunc:
            case TokenKind::KwLet:
            case TokenKind::KwVar:
            case TokenKind::KwIf:
            case TokenKind::KwWhile:
            case TokenKind::KwLoop:
            case TokenKind::KwFor:
            case TokenKind::KwReturn:
            case TokenKind::KwStruct:
            case TokenKind::KwClass:
            case TokenKind::KwComponent:
            case TokenKind::At:
                return;
            default:
                advance();
                break;
        }
    }
}

std::vector<std::string> Parser::parse_attributes(std::unordered_map<std::string, std::string>* out_meta) {
    std::vector<std::string> attrs;
    while (match(TokenKind::At)) {
        if (!expect(TokenKind::Identifier, "expected attribute name after `@`")) {
            break;
        }
        std::string attr_name(previous().lexeme);
        attrs.push_back(attr_name);
        if (match(TokenKind::LParen)) {
            if (!check(TokenKind::RParen)) {
                do {
                    if (!expect(TokenKind::Identifier, "expected metadata key inside `@attr(...)`")) {
                        break;
                    }
                    std::string key(previous().lexeme);
                    std::string val = "true";
                    if (match(TokenKind::Equal)) {
                        std::string sign;
                        if (match(TokenKind::Minus)) {
                            sign = "-";
                        }
                        if (match(TokenKind::IntLiteral) || match(TokenKind::FloatLiteral)) {
                            val = sign + std::string(previous().lexeme);
                        } else if (match(TokenKind::StringLiteral)) {
                            val = previous().string_value;
                        } else if (match(TokenKind::KwTrue)) {
                            val = "true";
                        } else if (match(TokenKind::KwFalse)) {
                            val = "false";
                        } else if (match(TokenKind::Identifier)) {
                            val = std::string(previous().lexeme);
                        } else {
                            diagnostics_.error(peek().span, "expected literal value for attribute argument");
                            break;
                        }
                    }
                    if (out_meta) {
                        (*out_meta)[std::move(key)] = std::move(val);
                    }
                } while (match(TokenKind::Comma));
            }
            (void)expect(TokenKind::RParen, "expected `)` after attribute arguments");
        }
    }
    return attrs;
}

Program Parser::parse_program() {
    Program program;
    while (!is_at_end()) {
        if (match(TokenKind::Semicolon)) {
            continue;
        }
        if (auto stmt = parse_statement()) {
            program.statements.push_back(std::move(stmt));
        } else {
            synchronize();
        }
    }
    monomorphize_program(program, diagnostics_);
    return program;
}

StmtPtr Parser::parse_statement() {
    auto attrs = parse_attributes();

    if (match(TokenKind::KwStruct)) {
        return parse_type_decl(TypeDeclKind::Struct, std::move(attrs));
    }
    if (match(TokenKind::KwClass)) {
        return parse_type_decl(TypeDeclKind::Class, std::move(attrs));
    }
    if (match(TokenKind::KwComponent)) {
        return parse_type_decl(TypeDeclKind::Component, std::move(attrs));
    }
    if (match(TokenKind::KwFunc)) {
        return parse_func_decl(std::move(attrs));
    }

    if (!attrs.empty()) {
        diagnostics_.error(
            peek().span,
            "attributes (`@...`) can only be attached to `struct`, `class`, `component`, `func`, or fields"
        );
    }

    if (match(TokenKind::KwImport)) {
        return parse_import_stmt();
    }
    if (match(TokenKind::KwInterface)) {
        return parse_interface_decl();
    }
    if (match(TokenKind::KwEnum)) {
        return parse_enum_decl();
    }
    if (match(TokenKind::KwLet)) {
        return parse_var_decl(false);
    }
    if (match(TokenKind::KwVar)) {
        return parse_var_decl(true);
    }
    if (match(TokenKind::KwReturn)) {
        return parse_return_stmt();
    }
    if (match(TokenKind::KwWhile)) {
        return parse_while_stmt();
    }
    if (match(TokenKind::KwLoop)) {
        return parse_loop_stmt();
    }
    if (match(TokenKind::KwFor)) {
        return parse_for_stmt();
    }
    if (match(TokenKind::KwBreak)) {
        return parse_break_stmt();
    }
    if (match(TokenKind::KwContinue)) {
        return parse_continue_stmt();
    }
    if (match(TokenKind::KwDefer)) {
        return parse_defer_stmt();
    }
    return parse_expr_stmt();
}

StmtPtr Parser::parse_import_stmt() {
    const SourceSpan start_span = previous().span;
    std::string path;
    if (match(TokenKind::StringLiteral)) {
        path = previous().string_value;
    } else if (expect(TokenKind::Identifier, "expected module path string or identifier after `import`")) {
        path = std::string(previous().lexeme);
    } else {
        return nullptr;
    }
    match(TokenKind::Semicolon);
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = ImportStmt{.module_path = std::move(path)},
    });
}

StmtPtr Parser::parse_interface_decl() {
    const SourceSpan start_span = previous().span;
    if (!expect(TokenKind::Identifier, "expected interface name after `interface`")) {
        return nullptr;
    }
    std::string name(previous().lexeme);
    if (!expect(TokenKind::LBrace, "expected `{` after interface name")) {
        return nullptr;
    }

    InterfaceDeclStmt idecl;
    idecl.name = std::move(name);

    while (!check(TokenKind::RBrace) && !is_at_end()) {
        if (match(TokenKind::Semicolon)) continue;
        if (!expect(TokenKind::KwFunc, "expected `func` method signature inside `interface`")) {
            synchronize();
            continue;
        }
        const SourceSpan mstart = previous().span;
        if (!expect(TokenKind::Identifier, "expected method name")) return nullptr;
        std::string mname(previous().lexeme);
        if (!expect(TokenKind::LParen, "expected `(` after method name")) return nullptr;

        std::vector<Param> params;
        if (!check(TokenKind::RParen)) {
            do {
                if (!expect(TokenKind::Identifier, "expected parameter name")) return nullptr;
                const Token& ptok = previous();
                std::optional<TypeExpr> ptype;
                SourceSpan pspan = ptok.span;
                if (match(TokenKind::Colon)) {
                    ptype = parse_type_expr();
                    if (!ptype) return nullptr;
                    pspan = merge_spans(pspan, ptype->span);
                }
                params.push_back(Param{.name = std::string(ptok.lexeme), .type = std::move(ptype), .default_value = nullptr, .span = pspan});
            } while (match(TokenKind::Comma));
        }
        if (!expect(TokenKind::RParen, "expected `)` after parameters")) return nullptr;

        std::vector<std::string> effects;
        while (match(TokenKind::Less)) {
            if (!expect(TokenKind::Identifier, "expected effect specifier name")) return nullptr;
            effects.emplace_back(previous().lexeme);
            if (!expect(TokenKind::Greater, "expected `>` after effect specifier")) return nullptr;
        }

        std::optional<TypeExpr> ret;
        if (match(TokenKind::Arrow)) {
            ret = parse_type_expr();
            if (!ret) return nullptr;
        }
        match(TokenKind::Semicolon);

        idecl.methods.push_back(InterfaceMethodSig{
            .name = std::move(mname),
            .params = std::move(params),
            .effects = std::move(effects),
            .return_type = std::move(ret),
            .span = merge_spans(mstart, previous().span),
        });
    }

    if (!expect(TokenKind::RBrace, "expected `}` to close interface declaration")) {
        return nullptr;
    }

    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = std::move(idecl),
    });
}

StmtPtr Parser::parse_enum_decl() {
    const SourceSpan start_span = previous().span;
    if (!expect(TokenKind::Identifier, "expected enum name after `enum`")) {
        return nullptr;
    }
    std::string name(previous().lexeme);
    if (!expect(TokenKind::LBrace, "expected `{` after enum name")) {
        return nullptr;
    }

    std::vector<std::string> variants;
    std::unordered_map<std::string, std::vector<TypeExpr>> variant_payloads;
    while (!check(TokenKind::RBrace) && !is_at_end()) {
        if (!expect(TokenKind::Identifier, "expected enum variant name")) {
            return nullptr;
        }
        std::string vname(previous().lexeme);
        variants.push_back(vname);
        if (match(TokenKind::LParen)) {
            std::vector<TypeExpr> ptypes;
            if (!check(TokenKind::RParen)) {
                do {
                    auto pt = parse_type_expr();
                    if (!pt) return nullptr;
                    ptypes.push_back(std::move(*pt));
                } while (match(TokenKind::Comma));
            }
            if (!expect(TokenKind::RParen, "expected `)` after enum variant payload types")) {
                return nullptr;
            }
            variant_payloads[vname] = std::move(ptypes);
        }
        match(TokenKind::Comma);
        match(TokenKind::Semicolon);
    }
    if (!expect(TokenKind::RBrace, "expected `}` to close enum declaration")) {
        return nullptr;
    }

    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = EnumDeclStmt{
            .name = std::move(name),
            .variants = std::move(variants),
            .variant_payloads = std::move(variant_payloads),
        },
    });
}

StmtPtr Parser::parse_for_stmt() {
    const SourceSpan start_span = previous().span;
    if (!expect(TokenKind::Identifier, "expected loop variable name after `for`")) {
        return nullptr;
    }
    std::string var_name(previous().lexeme);
    if (!expect(TokenKind::KwIn, "expected `in` after `for` loop variable")) {
        return nullptr;
    }
    auto iterable = parse_expression();
    if (!iterable) {
        return nullptr;
    }
    auto body = parse_block();
    if (!body) {
        return nullptr;
    }
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = ForStmt{
            .var_name = std::move(var_name),
            .iterable = std::move(iterable),
            .body = std::move(*body),
        },
    });
}

StmtPtr Parser::parse_var_decl(bool is_mutable) {
    const SourceSpan start_span = previous().span;

    if (!expect(TokenKind::Identifier, "expected variable name")) {
        return nullptr;
    }
    std::string name(previous().lexeme);

    std::optional<TypeExpr> type;
    if (match(TokenKind::Colon)) {
        type = parse_type_expr();
        if (!type) {
            return nullptr;
        }
    }

    if (!expect(TokenKind::Equal, "expected `=` and an initial value in variable declaration")) {
        return nullptr;
    }

    auto init = parse_expression();
    if (!init) {
        return nullptr;
    }

    match(TokenKind::Semicolon);
    const SourceSpan full_span = merge_spans(start_span, init->span);
    return std::make_unique<Stmt>(Stmt{
        .span = full_span,
        .node = VarDeclStmt{
            .is_mutable = is_mutable,
            .name = std::move(name),
            .type = std::move(type),
            .initializer = std::move(init),
        },
    });
}

std::optional<FuncDeclStmt> Parser::parse_func_decl_raw(std::vector<std::string> attributes) {
    const SourceSpan start_span = previous().span;

    if (!expect(TokenKind::Identifier, "expected function name after `func`")) {
        return std::nullopt;
    }
    std::string name(previous().lexeme);

    std::vector<std::string> type_params;
    std::unordered_map<std::string, std::string> type_constraints;
    if (match(TokenKind::Less)) {
        do {
            if (!expect(TokenKind::Identifier, "expected generic type parameter name")) {
                return std::nullopt;
            }
            std::string tp(previous().lexeme);
            if (match(TokenKind::Colon)) {
                if (!expect(TokenKind::Identifier, "expected interface constraint name after `:`")) {
                    return std::nullopt;
                }
                type_constraints[tp] = std::string(previous().lexeme);
            }
            type_params.push_back(std::move(tp));
        } while (match(TokenKind::Comma));
        if (!expect(TokenKind::Greater, "expected `>` after generic type parameters")) {
            return std::nullopt;
        }
    }

    if (!expect(TokenKind::LParen, "expected `(` after function name")) {
        return std::nullopt;
    }

    std::vector<Param> params;
    bool seen_default = false;
    if (!check(TokenKind::RParen)) {
        do {
            if (!expect(TokenKind::Identifier, "expected parameter name")) {
                return std::nullopt;
            }
            const Token& param_tok = previous();
            std::optional<TypeExpr> param_type;
            SourceSpan param_span = param_tok.span;
            if (match(TokenKind::Colon)) {
                param_type = parse_type_expr();
                if (!param_type) {
                    return std::nullopt;
                }
                param_span = merge_spans(param_span, param_type->span);
            }
            ExprPtr default_val;
            if (match(TokenKind::Equal)) {
                default_val = parse_expression();
                if (!default_val) {
                    return std::nullopt;
                }
                param_span = merge_spans(param_span, default_val->span);
                seen_default = true;
            } else if (seen_default) {
                diagnostics_.error(
                    param_span,
                    std::format("parameter `{}` without default value cannot follow a parameter with a default value", param_tok.lexeme)
                );
            }
            params.push_back(Param{
                .name = std::string(param_tok.lexeme),
                .type = std::move(param_type),
                .default_value = std::move(default_val),
                .span = param_span,
            });
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::RParen, "expected `)` after parameter list")) {
        return std::nullopt;
    }

    // Optional Verse-style effect specifiers: e.g. <decides> <suspends>
    std::vector<std::string> effects;
    while (match(TokenKind::Less)) {
        if (!expect(TokenKind::Identifier, "expected effect specifier name inside `<...>`")) {
            return std::nullopt;
        }
        effects.emplace_back(previous().lexeme);
        if (!expect(TokenKind::Greater, "expected `>` after effect specifier")) {
            return std::nullopt;
        }
    }

    // Optional return type: `-> Type`
    std::optional<TypeExpr> return_type;
    if (match(TokenKind::Arrow)) {
        return_type = parse_type_expr();
        if (!return_type) {
            return std::nullopt;
        }
    }

    auto body = parse_block();
    if (!body) {
        return std::nullopt;
    }

    const SourceSpan full_span = merge_spans(start_span, previous().span);
    return FuncDeclStmt{
        .attributes = std::move(attributes),
        .name = std::move(name),
        .type_params = std::move(type_params),
        .type_constraints = std::move(type_constraints),
        .params = std::move(params),
        .effects = std::move(effects),
        .return_type = std::move(return_type),
        .body = std::move(*body),
        .span = full_span,
    };
}

std::optional<FuncDeclStmt> Parser::parse_operator_decl_raw(std::vector<std::string> attributes) {
    const SourceSpan start_span = previous().span;

    const TokenKind op_tok = peek().kind;
    if (op_tok != TokenKind::Plus && op_tok != TokenKind::Minus &&
        op_tok != TokenKind::Star && op_tok != TokenKind::Slash) {
        diagnostics_.error(
            peek().span,
            "expected overloadable operator (`+`, `-`, `*`, or `/`) after `operator`"
        );
        return std::nullopt;
    }
    advance();

    if (!expect(TokenKind::LParen, "expected `(` after operator symbol")) {
        return std::nullopt;
    }

    std::vector<Param> params;
    if (!check(TokenKind::RParen)) {
        do {
            if (!expect(TokenKind::Identifier, "expected parameter name")) {
                return std::nullopt;
            }
            const Token& param_tok = previous();
            std::optional<TypeExpr> param_type;
            SourceSpan param_span = param_tok.span;
            if (match(TokenKind::Colon)) {
                param_type = parse_type_expr();
                if (!param_type) {
                    return std::nullopt;
                }
                param_span = merge_spans(param_span, param_type->span);
            }
            params.push_back(Param{
                .name = std::string(param_tok.lexeme),
                .type = std::move(param_type),
                .default_value = nullptr,
                .span = param_span,
            });
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::RParen, "expected `)` after operator parameters")) {
        return std::nullopt;
    }

    std::string canonical_name;
    if (op_tok == TokenKind::Minus && params.empty()) {
        canonical_name = "__op_neg";
    } else if (params.size() == 1) {
        switch (op_tok) {
            case TokenKind::Plus: canonical_name = "__op_add"; break;
            case TokenKind::Minus: canonical_name = "__op_sub"; break;
            case TokenKind::Star: canonical_name = "__op_mul"; break;
            case TokenKind::Slash: canonical_name = "__op_div"; break;
            default: break;
        }
    } else {
        diagnostics_.error(
            start_span,
            "binary operators (`+`, `-`, `*`, `/`) require 1 parameter, and unary `-` requires 0 parameters"
        );
        return std::nullopt;
    }

    std::vector<std::string> effects;
    while (match(TokenKind::Less)) {
        if (!expect(TokenKind::Identifier, "expected effect specifier name inside `<...>`")) {
            return std::nullopt;
        }
        effects.emplace_back(previous().lexeme);
        if (!expect(TokenKind::Greater, "expected `>` after effect specifier")) {
            return std::nullopt;
        }
    }

    std::optional<TypeExpr> return_type;
    if (match(TokenKind::Arrow)) {
        return_type = parse_type_expr();
        if (!return_type) {
            return std::nullopt;
        }
    }

    auto body = parse_block();
    if (!body) {
        return std::nullopt;
    }

    return FuncDeclStmt{
        .attributes = std::move(attributes),
        .name = std::move(canonical_name),
        .params = std::move(params),
        .effects = std::move(effects),
        .return_type = std::move(return_type),
        .body = std::move(*body),
        .span = merge_spans(start_span, previous().span),
    };
}

StmtPtr Parser::parse_func_decl(std::vector<std::string> attributes) {
    auto fn = parse_func_decl_raw(std::move(attributes));
    if (!fn) {
        return nullptr;
    }
    const SourceSpan span = fn->span;
    return std::make_unique<Stmt>(Stmt{
        .span = span,
        .node = std::move(*fn),
    });
}

std::optional<FieldDecl> Parser::parse_field_decl(
    TypeDeclKind owner_kind,
    std::vector<std::string> attributes,
    std::unordered_map<std::string, std::string> export_meta
) {
    const SourceSpan start_span = peek().span;
    bool is_mutable = (owner_kind == TypeDeclKind::Struct);

    if (match(TokenKind::KwVar)) {
        is_mutable = true;
    } else if (match(TokenKind::KwLet)) {
        is_mutable = false;
    } else if (owner_kind != TypeDeclKind::Struct) {
        // Class/component fields require explicit `let` or `var` for clarity.
        diagnostics_.error(
            peek().span,
            "class/component fields must start with `var` or `let`",
            "write `var field_name: Type = ...` or `let field_name: Type = ...`"
        );
        return std::nullopt;
    }

    if (!expect(TokenKind::Identifier, "expected field name")) {
        return std::nullopt;
    }
    std::string field_name(previous().lexeme);

    if (!expect(TokenKind::Colon, "expected `:` and field type")) {
        return std::nullopt;
    }

    auto type = parse_type_expr();
    if (!type) {
        return std::nullopt;
    }

    ExprPtr default_val;
    if (match(TokenKind::Equal)) {
        default_val = parse_expression();
        if (!default_val) {
            return std::nullopt;
        }
    }

    match(TokenKind::Comma);
    match(TokenKind::Semicolon);

    const SourceSpan end_span = default_val ? default_val->span : type->span;
    return FieldDecl{
        .attributes = std::move(attributes),
        .export_meta = std::move(export_meta),
        .is_mutable = is_mutable,
        .name = std::move(field_name),
        .type = std::move(*type),
        .default_value = std::move(default_val),
        .span = merge_spans(start_span, end_span),
    };
}

std::optional<SignalDecl> Parser::parse_signal_decl() {
    const SourceSpan start_span = previous().span;

    if (!expect(TokenKind::Identifier, "expected signal name after `signal`")) {
        return std::nullopt;
    }
    std::string name(previous().lexeme);

    if (!expect(TokenKind::LParen, "expected `(` after signal name")) {
        return std::nullopt;
    }

    std::vector<Param> params;
    if (!check(TokenKind::RParen)) {
        do {
            if (!expect(TokenKind::Identifier, "expected signal parameter name")) {
                return std::nullopt;
            }
            const Token& param_tok = previous();
            std::optional<TypeExpr> param_type;
            SourceSpan param_span = param_tok.span;
            if (match(TokenKind::Colon)) {
                param_type = parse_type_expr();
                if (!param_type) {
                    return std::nullopt;
                }
                param_span = merge_spans(param_span, param_type->span);
            }
            params.push_back(Param{
                .name = std::string(param_tok.lexeme),
                .type = std::move(param_type),
                .default_value = nullptr,
                .span = param_span,
            });
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::RParen, "expected `)` after signal parameters")) {
        return std::nullopt;
    }
    match(TokenKind::Semicolon);

    return SignalDecl{
        .name = std::move(name),
        .params = std::move(params),
        .span = merge_spans(start_span, previous().span),
    };
}

StmtPtr Parser::parse_type_decl(TypeDeclKind kind, std::vector<std::string> attributes) {
    const SourceSpan start_span = previous().span;

    if (!expect(TokenKind::Identifier, "expected type name")) {
        return nullptr;
    }
    std::string type_name(previous().lexeme);

    std::vector<std::string> type_params;
    std::unordered_map<std::string, std::string> type_constraints;
    if (match(TokenKind::Less)) {
        do {
            if (!expect(TokenKind::Identifier, "expected generic type parameter name")) {
                return nullptr;
            }
            std::string tp(previous().lexeme);
            if (match(TokenKind::Colon)) {
                if (!expect(TokenKind::Identifier, "expected interface constraint name after `:`")) {
                    return nullptr;
                }
                type_constraints[tp] = std::string(previous().lexeme);
            }
            type_params.push_back(std::move(tp));
        } while (match(TokenKind::Comma));
        if (!expect(TokenKind::Greater, "expected `>` after generic type parameters")) {
            return nullptr;
        }
    }

    std::vector<std::string> interfaces;
    if (match(TokenKind::Colon)) {
        do {
            if (!expect(TokenKind::Identifier, "expected interface name after `:`")) {
                return nullptr;
            }
            interfaces.emplace_back(previous().lexeme);
        } while (match(TokenKind::Comma));
    }

    if (!expect(TokenKind::LBrace, "expected `{` to start type body")) {
        return nullptr;
    }

    TypeDeclStmt decl;
    decl.attributes = std::move(attributes);
    decl.kind = kind;
    decl.name = std::move(type_name);
    decl.type_params = std::move(type_params);
    decl.type_constraints = std::move(type_constraints);
    decl.interfaces = std::move(interfaces);

    while (!check(TokenKind::RBrace) && !is_at_end()) {
        if (match(TokenKind::Semicolon)) {
            continue;
        }

        std::unordered_map<std::string, std::string> member_meta;
        auto member_attrs = parse_attributes(&member_meta);
        if (match(TokenKind::KwFunc)) {
            if (auto method = parse_func_decl_raw(std::move(member_attrs))) {
                decl.methods.push_back(std::move(*method));
            } else {
                synchronize();
            }
        } else if (match(TokenKind::KwOperator)) {
            if (auto op_method = parse_operator_decl_raw(std::move(member_attrs))) {
                decl.methods.push_back(std::move(*op_method));
            } else {
                synchronize();
            }
        } else if (match(TokenKind::KwSignal)) {
            if (auto sig = parse_signal_decl()) {
                decl.signals.push_back(std::move(*sig));
            } else {
                synchronize();
            }
        } else {
            if (auto field = parse_field_decl(kind, std::move(member_attrs), std::move(member_meta))) {
                decl.fields.push_back(std::move(*field));
            } else {
                synchronize();
            }
        }
    }

    if (!expect(TokenKind::RBrace, "expected `}` to close type body")) {
        return nullptr;
    }

    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = std::move(decl),
    });
}

StmtPtr Parser::parse_return_stmt() {
    const SourceSpan start_span = previous().span;
    ExprPtr value;

    if (!check(TokenKind::Semicolon) && !check(TokenKind::RBrace) && !is_at_end() && same_line_as_previous()) {
        value = parse_expression();
        if (!value) {
            return nullptr;
        }
    }

    match(TokenKind::Semicolon);
    const SourceSpan end_span = value ? value->span : start_span;
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, end_span),
        .node = ReturnStmt{.value = std::move(value)},
    });
}

StmtPtr Parser::parse_while_stmt() {
    const SourceSpan start_span = previous().span;
    auto cond = parse_expression();
    if (!cond) {
        return nullptr;
    }
    auto body = parse_block();
    if (!body) {
        return nullptr;
    }
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = WhileStmt{
            .condition = std::move(cond),
            .body = std::move(*body),
        },
    });
}

StmtPtr Parser::parse_loop_stmt() {
    const SourceSpan start_span = previous().span;
    auto body = parse_block();
    if (!body) {
        return nullptr;
    }
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = LoopStmt{.body = std::move(*body)},
    });
}

StmtPtr Parser::parse_break_stmt() {
    const SourceSpan span = previous().span;
    match(TokenKind::Semicolon);
    return std::make_unique<Stmt>(Stmt{.span = span, .node = BreakStmt{}});
}

StmtPtr Parser::parse_continue_stmt() {
    const SourceSpan span = previous().span;
    match(TokenKind::Semicolon);
    return std::make_unique<Stmt>(Stmt{.span = span, .node = ContinueStmt{}});
}

StmtPtr Parser::parse_defer_stmt() {
    const SourceSpan start_span = previous().span;
    BlockExpr body;
    if (check(TokenKind::LBrace)) {
        auto blk = parse_block();
        if (!blk) {
            return nullptr;
        }
        body = std::move(*blk);
    } else {
        auto expr = parse_expression();
        if (!expr) {
            return nullptr;
        }
        const bool had_semi = match(TokenKind::Semicolon);
        const SourceSpan es = expr->span;
        body.statements.push_back(std::make_unique<Stmt>(Stmt{
            .span = es,
            .node = ExprStmt{.expr = std::move(expr), .has_semicolon = had_semi},
        }));
    }
    return std::make_unique<Stmt>(Stmt{
        .span = merge_spans(start_span, previous().span),
        .node = DeferStmt{.body = std::move(body)},
    });
}

StmtPtr Parser::parse_expr_stmt() {
    auto expr = parse_expression();
    if (!expr) {
        return nullptr;
    }
    const bool had_semi = match(TokenKind::Semicolon);
    const SourceSpan span = expr->span;
    return std::make_unique<Stmt>(Stmt{
        .span = span,
        .node = ExprStmt{
            .expr = std::move(expr),
            .has_semicolon = had_semi,
        },
    });
}

std::optional<TypeExpr> Parser::parse_type_expr() {
    // Function type: `(int, float) -> bool` or `() -> void`
    if (match(TokenKind::LParen)) {
        const SourceSpan start = previous().span;
        std::vector<TypeExpr> ptypes;
        if (!check(TokenKind::RParen)) {
            do {
                auto pt = parse_type_expr();
                if (!pt) return std::nullopt;
                ptypes.push_back(std::move(*pt));
            } while (match(TokenKind::Comma));
        }
        if (!expect(TokenKind::RParen, "expected `)` after function parameter types")) {
            return std::nullopt;
        }
        if (!expect(TokenKind::Arrow, "expected `->` and return type for function type")) {
            return std::nullopt;
        }
        auto ret = parse_type_expr();
        if (!ret) return std::nullopt;
        SourceSpan span = merge_spans(start, ret->span);
        std::string label = "(";
        for (std::size_t i = 0; i < ptypes.size(); ++i) {
            if (i > 0) label += ", ";
            label += ptypes[i].name + (ptypes[i].optional ? "?" : "");
        }
        label += ") -> " + ret->name + (ret->optional ? "?" : "");
        return TypeExpr{
            .name = std::move(label),
            .is_list = false,
            .is_map = false,
            .is_func = true,
            .key_type = {},
            .element_type = {},
            .param_types = std::move(ptypes),
            .func_return_type = std::make_shared<TypeExpr>(std::move(*ret)),
            .optional = false,
            .span = span,
        };
    }

    // Shorthand list `[T]` OR Verse-style map `[K]V`!
    if (match(TokenKind::LBracket)) {
        const SourceSpan start = previous().span;
        if (!expect(TokenKind::Identifier, "expected type name inside `[...]`")) {
            return std::nullopt;
        }
        std::string first(previous().lexeme);
        if (!expect(TokenKind::RBracket, "expected `]` after type name")) {
            return std::nullopt;
        }
        SourceSpan span = merge_spans(start, previous().span);

        // Verse-style map shorthand: `[string]int` when immediately followed by value type on same line!
        if (check(TokenKind::Identifier) && same_line_as_previous()) {
            advance();
            std::string val_t(previous().lexeme);
            span = merge_spans(span, previous().span);
            bool optional = false;
            if (match(TokenKind::Question)) {
                optional = true;
                span = merge_spans(span, previous().span);
            }
            return TypeExpr{
                .name = std::format("Map<{}, {}>", first, val_t),
                .is_list = false,
                .is_map = true,
                .key_type = std::move(first),
                .element_type = std::move(val_t),
                .optional = optional,
                .span = span,
            };
        }

        bool optional = false;
        if (match(TokenKind::Question)) {
            optional = true;
            span = merge_spans(span, previous().span);
        }
        return TypeExpr{
            .name = std::format("[{}]", first),
            .is_list = true,
            .is_map = false,
            .key_type = {},
            .element_type = std::move(first),
            .optional = optional,
            .span = span,
        };
    }

    if (!expect(TokenKind::Identifier, "expected type name")) {
        return std::nullopt;
    }
    const Token& name_tok = previous();
    SourceSpan span = name_tok.span;

    // Generic list type: `List<T>`
    if (name_tok.lexeme == "List" && match(TokenKind::Less)) {
        if (!expect(TokenKind::Identifier, "expected element type inside `List<...>`")) {
            return std::nullopt;
        }
        std::string elem(previous().lexeme);
        if (!expect(TokenKind::Greater, "expected `>` after `List<...>`")) {
            return std::nullopt;
        }
        span = merge_spans(span, previous().span);
        bool optional = false;
        if (match(TokenKind::Question)) {
            optional = true;
            span = merge_spans(span, previous().span);
        }
        return TypeExpr{
            .name = std::format("[{}]", elem),
            .is_list = true,
            .is_map = false,
            .key_type = {},
            .element_type = std::move(elem),
            .optional = optional,
            .span = span,
        };
    }

    // Generic map type: `Map<K, V>`
    if (name_tok.lexeme == "Map" && match(TokenKind::Less)) {
        if (!expect(TokenKind::Identifier, "expected key type inside `Map<K, V>`")) {
            return std::nullopt;
        }
        std::string key_t(previous().lexeme);
        if (!expect(TokenKind::Comma, "expected `,` between key and value types in `Map<K, V>`")) {
            return std::nullopt;
        }
        if (!expect(TokenKind::Identifier, "expected value type inside `Map<K, V>`")) {
            return std::nullopt;
        }
        std::string val_t(previous().lexeme);
        if (!expect(TokenKind::Greater, "expected `>` after `Map<K, V>`")) {
            return std::nullopt;
        }
        span = merge_spans(span, previous().span);
        bool optional = false;
        if (match(TokenKind::Question)) {
            optional = true;
            span = merge_spans(span, previous().span);
        }
        return TypeExpr{
            .name = std::format("Map<{}, {}>", key_t, val_t),
            .is_list = false,
            .is_map = true,
            .key_type = std::move(key_t),
            .element_type = std::move(val_t),
            .optional = optional,
            .span = span,
        };
    }

    // Built-in weak reference type: `Weak<T>`
    if (name_tok.lexeme == "Weak" && match(TokenKind::Less)) {
        if (!expect(TokenKind::Identifier, "expected target class type inside `Weak<...>`")) {
            return std::nullopt;
        }
        std::string target(previous().lexeme);
        if (!expect(TokenKind::Greater, "expected `>` after `Weak<...>`")) {
            return std::nullopt;
        }
        span = merge_spans(span, previous().span);
        bool optional = false;
        if (match(TokenKind::Question)) {
            optional = true;
            span = merge_spans(span, previous().span);
        }
        return TypeExpr{
            .name = std::format("Weak<{}>", target),
            .is_list = false,
            .is_map = false,
            .is_func = false,
            .is_weak = true,
            .key_type = {},
            .element_type = std::move(target),
            .optional = optional,
            .span = span,
        };
    }

    // User-defined generic type instantiation: `Pair<int, string>`, `Pool<Hero>`
    if (match(TokenKind::Less)) {
        std::vector<TypeExpr> targs;
        do {
            auto ta = parse_type_expr();
            if (!ta) return std::nullopt;
            targs.push_back(std::move(*ta));
        } while (match(TokenKind::Comma));
        if (!expect(TokenKind::Greater, "expected `>` after generic type arguments")) {
            return std::nullopt;
        }
        span = merge_spans(span, previous().span);
        bool optional = false;
        if (match(TokenKind::Question)) {
            optional = true;
            span = merge_spans(span, previous().span);
        }
        std::string base(name_tok.lexeme);
        std::string mangled = mangle_generic_name(base, targs);
        return TypeExpr{
            .name = std::move(mangled),
            .is_list = false,
            .is_map = false,
            .is_func = false,
            .is_weak = false,
            .key_type = {},
            .element_type = {},
            .generic_base = std::move(base),
            .type_args = std::move(targs),
            .optional = optional,
            .span = span,
        };
    }

    bool optional = false;
    if (match(TokenKind::Question)) {
        optional = true;
        span = merge_spans(span, previous().span);
    }
    return TypeExpr{
        .name = std::string(name_tok.lexeme),
        .is_list = false,
        .is_map = false,
        .key_type = {},
        .element_type = {},
        .optional = optional,
        .span = span,
    };
}

std::optional<BlockExpr> Parser::parse_block() {
    if (!expect(TokenKind::LBrace, "expected `{` to start block")) {
        return std::nullopt;
    }

    BlockExpr block;
    while (!check(TokenKind::RBrace) && !is_at_end()) {
        if (match(TokenKind::Semicolon)) {
            continue;
        }
        if (auto stmt = parse_statement()) {
            block.statements.push_back(std::move(stmt));
        } else {
            synchronize();
        }
    }

    if (!expect(TokenKind::RBrace, "expected `}` to close block")) {
        return std::nullopt;
    }

    if (!block.statements.empty()) {
        if (auto* expr_stmt = std::get_if<ExprStmt>(&block.statements.back()->node)) {
            if (!expr_stmt->has_semicolon) {
                block.tail_expr = std::move(expr_stmt->expr);
                block.statements.pop_back();
            }
        }
    }

    return block;
}

ExprPtr Parser::parse_expression() {
    return parse_assignment();
}

ExprPtr Parser::parse_assignment() {
    auto lhs = parse_precedence(1);
    if (!lhs) {
        return nullptr;
    }

    if (is_assignment_op(peek().kind)) {
        const Token& op_tok = advance();
        auto rhs = parse_assignment();
        if (!rhs) {
            return nullptr;
        }

        const bool valid_target =
            std::holds_alternative<IdentifierExpr>(lhs->node) ||
            std::holds_alternative<MemberExpr>(lhs->node) ||
            std::holds_alternative<IndexExpr>(lhs->node);
        if (!valid_target) {
            diagnostics_.error(
                lhs->span,
                "invalid assignment target",
                "only variables, fields (`obj.field`), or list elements (`arr[i]`) can be assigned to"
            );
            return nullptr;
        }

        const SourceSpan full_span = merge_spans(lhs->span, rhs->span);
        return std::make_unique<Expr>(Expr{
            .span = full_span,
            .node = AssignExpr{
                .target = std::move(lhs),
                .op = op_tok.kind,
                .value = std::move(rhs),
            },
        });
    }

    return lhs;
}

ExprPtr Parser::parse_precedence(int min_prec) {
    auto left = parse_unary();
    if (!left) {
        return nullptr;
    }

    while (true) {
        const TokenKind op = peek().kind;

        // Coalesce operator `lhs ?? rhs` (right-associative, lower than `||` / arithmetic)
        if (op == TokenKind::QuestionQuestion && min_prec <= 1) {
            advance();
            auto right = parse_precedence(1);
            if (!right) {
                return nullptr;
            }
            const SourceSpan full_span = merge_spans(left->span, right->span);
            left = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = CoalesceExpr{.left = std::move(left), .right = std::move(right)},
            });
            continue;
        }

        // Range operator `start..end` (lower precedence than arithmetic, higher than assignment)
        if (op == TokenKind::DotDot && min_prec <= 1) {
            advance();
            auto right = parse_precedence(2);
            if (!right) {
                return nullptr;
            }
            const SourceSpan full_span = merge_spans(left->span, right->span);
            left = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = RangeExpr{.start = std::move(left), .end = std::move(right)},
            });
            continue;
        }

        const int prec = binary_precedence(op);
        if (prec < min_prec) {
            break;
        }

        if (op == TokenKind::Minus && !same_line_as_previous()) {
            break;
        }

        advance();
        auto right = parse_precedence(prec + 1);
        if (!right) {
            return nullptr;
        }

        const SourceSpan full_span = merge_spans(left->span, right->span);
        left = std::make_unique<Expr>(Expr{
            .span = full_span,
            .node = BinaryExpr{
                .op = op,
                .left = std::move(left),
                .right = std::move(right),
            },
        });
    }

    return left;
}

ExprPtr Parser::parse_unary() {
    if (check(TokenKind::Minus) || check(TokenKind::Bang)) {
        const Token& op_tok = advance();
        auto operand = parse_unary();
        if (!operand) {
            return nullptr;
        }
        const SourceSpan full_span = merge_spans(op_tok.span, operand->span);
        return std::make_unique<Expr>(Expr{
            .span = full_span,
            .node = UnaryExpr{
                .op = op_tok.kind,
                .operand = std::move(operand),
            },
        });
    }
    return parse_postfix();
}

ExprPtr Parser::parse_postfix() {
    auto expr = parse_primary();
    if (!expr) {
        return nullptr;
    }

    while (true) {
        if (std::holds_alternative<IdentifierExpr>(expr->node) && check(TokenKind::Less) && same_line_as_previous()) {
            auto is_generic_call_ahead = [&]() -> bool {
                std::size_t idx = 1;
                int depth = 1;
                while (depth > 0) {
                    const TokenKind tk = peek(idx).kind;
                    if (tk == TokenKind::EndOfFile || tk == TokenKind::Semicolon || tk == TokenKind::LBrace) return false;
                    if (tk == TokenKind::Less) ++depth;
                    else if (tk == TokenKind::Greater) --depth;
                    else if (tk != TokenKind::Identifier && tk != TokenKind::Comma &&
                             tk != TokenKind::LBracket && tk != TokenKind::RBracket &&
                             tk != TokenKind::Question && tk != TokenKind::LParen &&
                             tk != TokenKind::RParen && tk != TokenKind::Arrow) {
                        return false;
                    }
                    ++idx;
                }
                return peek(idx).kind == TokenKind::LParen;
            };
            if (is_generic_call_ahead()) {
                advance(); // consume '<'
                std::vector<TypeExpr> targs;
                do {
                    auto ta = parse_type_expr();
                    if (!ta) return nullptr;
                    targs.push_back(std::move(*ta));
                } while (match(TokenKind::Comma));
                if (!expect(TokenKind::Greater, "expected `>` after generic type arguments")) return nullptr;
                if (!expect(TokenKind::LParen, "expected `(` after generic type arguments")) return nullptr;
                std::vector<ExprPtr> args;
                if (!check(TokenKind::RParen)) {
                    do {
                        auto arg = parse_expression();
                        if (!arg) return nullptr;
                        args.push_back(std::move(arg));
                    } while (match(TokenKind::Comma));
                }
                if (!expect(TokenKind::RParen, "expected `)` after call arguments")) return nullptr;
                const SourceSpan full_span = merge_spans(expr->span, previous().span);
                expr = std::make_unique<Expr>(Expr{
                    .span = full_span,
                    .node = CallExpr{
                        .callee = std::move(expr),
                        .args = std::move(args),
                        .type_args = std::move(targs),
                    },
                });
                continue;
            }
        }

        if (check(TokenKind::LParen) && same_line_as_previous()) {
            advance(); // consume '('
            std::vector<ExprPtr> args;
            if (!check(TokenKind::RParen)) {
                do {
                    auto arg = parse_expression();
                    if (!arg) {
                        return nullptr;
                    }
                    args.push_back(std::move(arg));
                } while (match(TokenKind::Comma));
            }

            if (!expect(TokenKind::RParen, "expected `)` after call arguments")) {
                return nullptr;
            }

            const SourceSpan full_span = merge_spans(expr->span, previous().span);
            expr = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = CallExpr{
                    .callee = std::move(expr),
                    .args = std::move(args),
                },
            });
            continue;
        }

        if (check(TokenKind::LBracket) && same_line_as_previous()) {
            advance(); // consume '['
            auto idx = parse_expression();
            if (!idx) {
                return nullptr;
            }
            if (!expect(TokenKind::RBracket, "expected `]` after index expression")) {
                return nullptr;
            }
            const SourceSpan full_span = merge_spans(expr->span, previous().span);
            expr = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = IndexExpr{
                    .object = std::move(expr),
                    .index = std::move(idx),
                },
            });
            continue;
        }

        if (match(TokenKind::Dot)) {
            if (!expect(TokenKind::Identifier, "expected member name after `.`")) {
                return nullptr;
            }
            const Token& member_tok = previous();
            const SourceSpan full_span = merge_spans(expr->span, member_tok.span);
            expr = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = MemberExpr{
                    .object = std::move(expr),
                    .member = std::string(member_tok.lexeme),
                },
            });
            continue;
        }

        if (match(TokenKind::QuestionDot)) {
            if (!expect(TokenKind::Identifier, "expected member name after `?.`")) {
                return nullptr;
            }
            const Token& member_tok = previous();
            const SourceSpan full_span = merge_spans(expr->span, member_tok.span);
            expr = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = SafeMemberExpr{
                    .object = std::move(expr),
                    .member = std::string(member_tok.lexeme),
                },
            });
            continue;
        }

        if (check(TokenKind::Question) && same_line_as_previous()) {
            const Token& q_tok = advance();
            const SourceSpan full_span = merge_spans(expr->span, q_tok.span);
            expr = std::make_unique<Expr>(Expr{
                .span = full_span,
                .node = TryExpr{.operand = std::move(expr)},
            });
            continue;
        }

        break;
    }

    return expr;
}

ExprPtr Parser::parse_primary() {
    if (match(TokenKind::IntLiteral)) {
        const Token& tok = previous();
        auto parsed = parse_int_literal(tok.lexeme);
        if (!parsed) {
            diagnostics_.error(tok.span, "integer literal is out of 64-bit range");
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = tok.span,
            .node = IntLiteralExpr{.value = *parsed},
        });
    }

    if (match(TokenKind::FloatLiteral)) {
        const Token& tok = previous();
        auto parsed = parse_float_literal(tok.lexeme);
        if (!parsed) {
            diagnostics_.error(tok.span, "invalid floating-point literal");
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = tok.span,
            .node = FloatLiteralExpr{.value = *parsed},
        });
    }

    if (match(TokenKind::KwTrue)) {
        return std::make_unique<Expr>(Expr{
            .span = previous().span,
            .node = BoolLiteralExpr{.value = true},
        });
    }

    if (match(TokenKind::KwFalse)) {
        return std::make_unique<Expr>(Expr{
            .span = previous().span,
            .node = BoolLiteralExpr{.value = false},
        });
    }

    if (match(TokenKind::KwNone)) {
        return std::make_unique<Expr>(Expr{
            .span = previous().span,
            .node = NoneLiteralExpr{},
        });
    }

    if (match(TokenKind::StringLiteral)) {
        const Token& tok = previous();
        if (tok.has_interpolation) {
            return parse_interpolated_string(tok);
        }
        return std::make_unique<Expr>(Expr{
            .span = tok.span,
            .node = StringLiteralExpr{.value = tok.string_value},
        });
    }

    if (match(TokenKind::KwSelf)) {
        return std::make_unique<Expr>(Expr{
            .span = previous().span,
            .node = SelfExpr{},
        });
    }

    if (match(TokenKind::Identifier)) {
        const Token& tok = previous();

        // Verse-style map literal: `map { "a" => 1, "b" => 2 }`
        if (tok.lexeme == "map" && check(TokenKind::LBrace) && same_line_as_previous()) {
            advance(); // consume '{'
            std::vector<std::pair<ExprPtr, ExprPtr>> entries;
            while (!check(TokenKind::RBrace) && !is_at_end()) {
                auto key = parse_expression();
                if (!key) return nullptr;
                if (!expect(TokenKind::FatArrow, "expected `=>` between map key and value")) {
                    return nullptr;
                }
                auto val = parse_expression();
                if (!val) return nullptr;
                entries.emplace_back(std::move(key), std::move(val));
                match(TokenKind::Comma);
            }
            if (!expect(TokenKind::RBrace, "expected `}` to close map literal")) {
                return nullptr;
            }
            return std::make_unique<Expr>(Expr{
                .span = merge_spans(tok.span, previous().span),
                .node = MapLiteralExpr{.entries = std::move(entries)},
            });
        }

        // Enum variant syntax: `State::Chase`
        if (match(TokenKind::ColonColon)) {
            if (!expect(TokenKind::Identifier, "expected variant name after `::`")) {
                return nullptr;
            }
            const Token& var_tok = previous();
            return std::make_unique<Expr>(Expr{
                .span = merge_spans(tok.span, var_tok.span),
                .node = EnumVariantExpr{
                    .enum_name = std::string(tok.lexeme),
                    .variant_name = std::string(var_tok.lexeme),
                },
            });
        }
        return std::make_unique<Expr>(Expr{
            .span = tok.span,
            .node = IdentifierExpr{.name = std::string(tok.lexeme)},
        });
    }

    if (match(TokenKind::LBracket)) {
        const SourceSpan start = previous().span;
        std::vector<ExprPtr> elements;
        if (!check(TokenKind::RBracket)) {
            do {
                if (check(TokenKind::RBracket)) break; // allow trailing comma
                auto elem = parse_expression();
                if (!elem) {
                    return nullptr;
                }
                elements.push_back(std::move(elem));
            } while (match(TokenKind::Comma));
        }
        if (!expect(TokenKind::RBracket, "expected `]` after list literal")) {
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start, previous().span),
            .node = ListLiteralExpr{.elements = std::move(elements)},
        });
    }

    if (match(TokenKind::KwIf)) {
        return parse_if_expr();
    }

    if (match(TokenKind::KwMatch)) {
        return parse_match_expr();
    }

    if (match(TokenKind::KwAwait)) {
        const SourceSpan start = previous().span;
        auto target = parse_postfix();
        if (!target) {
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start, target->span),
            .node = AwaitExpr{.signal_expr = std::move(target)},
        });
    }

    if (match(TokenKind::KwSpawn)) {
        const SourceSpan start = previous().span;
        auto body = parse_postfix();
        if (!body) {
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start, body->span),
            .node = SpawnExpr{.body = std::move(body), .is_branch = false},
        });
    }

    if (match(TokenKind::KwBranch)) {
        const SourceSpan start = previous().span;
        auto body = parse_postfix();
        if (!body) {
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start, body->span),
            .node = SpawnExpr{.body = std::move(body), .is_branch = true},
        });
    }

    if (match(TokenKind::KwRace)) {
        return parse_concurrency_expr(ConcurrencyKind::Race);
    }

    if (match(TokenKind::KwSync)) {
        return parse_concurrency_expr(ConcurrencyKind::Sync);
    }

    if (match(TokenKind::KwRush)) {
        return parse_concurrency_expr(ConcurrencyKind::Rush);
    }

    if (check(TokenKind::LBrace)) {
        const SourceSpan start = peek().span;
        auto block = parse_block();
        if (!block) {
            return nullptr;
        }
        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start, previous().span),
            .node = std::move(*block),
        });
    }

    if (check(TokenKind::LParen)) {
        auto is_lambda_ahead = [&]() -> bool {
            std::size_t idx = 1;
            int depth = 1;
            while (depth > 0) {
                const TokenKind tk = peek(idx).kind;
                if (tk == TokenKind::EndOfFile) return false;
                if (tk == TokenKind::LParen) ++depth;
                else if (tk == TokenKind::RParen) --depth;
                ++idx;
            }
            const TokenKind after = peek(idx).kind;
            return after == TokenKind::FatArrow || after == TokenKind::Arrow;
        };

        if (is_lambda_ahead()) {
            const SourceSpan start = advance().span; // consume '('
            std::vector<Param> params;
            if (!check(TokenKind::RParen)) {
                do {
                    if (!expect(TokenKind::Identifier, "expected lambda parameter name")) {
                        return nullptr;
                    }
                    const Token& ptok = previous();
                    std::optional<TypeExpr> ptype;
                    SourceSpan pspan = ptok.span;
                    if (match(TokenKind::Colon)) {
                        ptype = parse_type_expr();
                        if (!ptype) return nullptr;
                        pspan = merge_spans(pspan, ptype->span);
                    }
                    params.push_back(Param{
                        .name = std::string(ptok.lexeme),
                        .type = std::move(ptype),
                        .default_value = nullptr,
                        .span = pspan,
                    });
                } while (match(TokenKind::Comma));
            }
            if (!expect(TokenKind::RParen, "expected `)` after lambda parameters")) {
                return nullptr;
            }
            std::optional<TypeExpr> ret_type;
            if (match(TokenKind::Arrow)) {
                ret_type = parse_type_expr();
                if (!ret_type) return nullptr;
            }
            if (!expect(TokenKind::FatArrow, "expected `=>` in lambda expression")) {
                return nullptr;
            }
            ExprPtr body;
            if (check(TokenKind::LBrace)) {
                const SourceSpan bstart = peek().span;
                auto blk = parse_block();
                if (!blk) return nullptr;
                body = std::make_unique<Expr>(Expr{
                    .span = merge_spans(bstart, previous().span),
                    .node = std::move(*blk),
                });
            } else {
                body = parse_expression();
                if (!body) return nullptr;
            }
            const SourceSpan end_span = body->span;
            return std::make_unique<Expr>(Expr{
                .span = merge_spans(start, end_span),
                .node = LambdaExpr{
                    .params = std::move(params),
                    .return_type = std::move(ret_type),
                    .body = std::move(body),
                },
            });
        }

        advance(); // consume '('
        auto inner = parse_expression();
        if (!inner) {
            return nullptr;
        }
        if (!expect(TokenKind::RParen, "expected `)` after grouped expression")) {
            return nullptr;
        }
        return inner;
    }

    diagnostics_.error(
        peek().span,
        std::format("unexpected token `{}`", peek().lexeme.empty() ? "end of file" : peek().lexeme),
        "expected an expression here"
    );
    return nullptr;
}

ExprPtr Parser::parse_if_expr() {
    const SourceSpan start_span = previous().span;

    // Support both `if let x = failable() { ... }` and `if (let x = failable()) { ... }`
    const bool paren_if_let = check(TokenKind::LParen) && peek(1).kind == TokenKind::KwLet;
    if (check(TokenKind::KwLet) || paren_if_let) {
        if (paren_if_let) {
            advance(); // consume '('
        }
        advance(); // consume 'let'

        if (!expect(TokenKind::Identifier, "expected binding name after `if let`")) {
            return nullptr;
        }
        std::string binding_name(previous().lexeme);

        if (!expect(TokenKind::Equal, "expected `=` in `if let` binding")) {
            return nullptr;
        }

        auto failable = parse_expression();
        if (!failable) {
            return nullptr;
        }

        if (paren_if_let && !expect(TokenKind::RParen, "expected `)` after `if (let ...)`")) {
            return nullptr;
        }

        auto then_block = parse_block();
        if (!then_block) {
            return nullptr;
        }

        std::optional<ExprPtr> else_branch;
        if (match(TokenKind::KwElse)) {
            if (match(TokenKind::KwIf)) {
                auto elif_expr = parse_if_expr();
                if (!elif_expr) {
                    return nullptr;
                }
                else_branch = std::move(elif_expr);
            } else {
                const SourceSpan else_start = peek().span;
                auto else_block = parse_block();
                if (!else_block) {
                    return nullptr;
                }
                else_branch = std::make_unique<Expr>(Expr{
                    .span = merge_spans(else_start, previous().span),
                    .node = std::move(*else_block),
                });
            }
        }

        return std::make_unique<Expr>(Expr{
            .span = merge_spans(start_span, previous().span),
            .node = IfLetExpr{
                .binding_name = std::move(binding_name),
                .failable_expr = std::move(failable),
                .then_branch = std::move(*then_block),
                .else_branch = std::move(else_branch),
            },
        });
    }

    auto cond = parse_expression();
    if (!cond) {
        return nullptr;
    }

    auto then_block = parse_block();
    if (!then_block) {
        return nullptr;
    }

    std::optional<ExprPtr> else_branch;
    if (match(TokenKind::KwElse)) {
        if (match(TokenKind::KwIf)) {
            auto elif_expr = parse_if_expr();
            if (!elif_expr) {
                return nullptr;
            }
            else_branch = std::move(elif_expr);
        } else {
            const SourceSpan else_start = peek().span;
            auto else_block = parse_block();
            if (!else_block) {
                return nullptr;
            }
            else_branch = std::make_unique<Expr>(Expr{
                .span = merge_spans(else_start, previous().span),
                .node = std::move(*else_block),
            });
        }
    }

    return std::make_unique<Expr>(Expr{
        .span = merge_spans(start_span, previous().span),
        .node = IfExpr{
            .condition = std::move(cond),
            .then_branch = std::move(*then_block),
            .else_branch = std::move(else_branch),
        },
    });
}

ExprPtr Parser::parse_match_expr() {
    const SourceSpan start_span = previous().span;
    auto subject = parse_expression();
    if (!subject) {
        return nullptr;
    }
    if (!expect(TokenKind::LBrace, "expected `{` after `match` subject")) {
        return nullptr;
    }

    std::vector<MatchArm> arms;
    while (!check(TokenKind::RBrace) && !is_at_end()) {
        const SourceSpan arm_start = peek().span;
        std::optional<ExprPtr> pattern;
        std::vector<std::string> bindings;

        if (check(TokenKind::Identifier) && peek().lexeme == "_") {
            advance(); // wildcard `_`
        } else {
            auto pat = parse_expression();
            if (!pat) {
                return nullptr;
            }
            if (auto* call = std::get_if<CallExpr>(&pat->node)) {
                if (std::holds_alternative<EnumVariantExpr>(call->callee->node)) {
                    bool all_idents = true;
                    for (const auto& a : call->args) {
                        if (!std::holds_alternative<IdentifierExpr>(a->node)) {
                            all_idents = false;
                            break;
                        }
                    }
                    if (all_idents) {
                        for (const auto& a : call->args) {
                            bindings.push_back(std::get<IdentifierExpr>(a->node).name);
                        }
                        pat = std::move(call->callee);
                    }
                }
            }
            pattern = std::move(pat);
        }

        if (!expect(TokenKind::FatArrow, "expected `=>` in `match` arm")) {
            return nullptr;
        }

        auto body = parse_expression();
        if (!body) {
            return nullptr;
        }

        match(TokenKind::Comma);
        match(TokenKind::Semicolon);

        const SourceSpan arm_end = body->span;
        arms.push_back(MatchArm{
            .pattern = std::move(pattern),
            .bindings = std::move(bindings),
            .body = std::move(body),
            .span = merge_spans(arm_start, arm_end),
        });
    }

    if (!expect(TokenKind::RBrace, "expected `}` to close `match` expression")) {
        return nullptr;
    }

    return std::make_unique<Expr>(Expr{
        .span = merge_spans(start_span, previous().span),
        .node = MatchExpr{
            .subject = std::move(subject),
            .arms = std::move(arms),
        },
    });
}

ExprPtr Parser::parse_interpolated_string(const Token& tok) {
    // Raw lexeme includes surrounding quotes; scan inside quotes so escaped `\{` stays literal.
    std::string_view inner = tok.lexeme;
    if (inner.size() >= 2 && inner.front() == '"' && inner.back() == '"') {
        inner = inner.substr(1, inner.size() - 2);
    }

    std::vector<ExprPtr> parts;
    std::vector<std::string> formats;
    std::string literal_buf;

    auto flush_literal = [&]() {
        if (!literal_buf.empty()) {
            parts.push_back(std::make_unique<Expr>(Expr{
                .span = tok.span,
                .node = StringLiteralExpr{.value = std::move(literal_buf)},
            }));
            formats.emplace_back();
            literal_buf.clear();
        }
    };

    std::size_t i = 0;
    while (i < inner.size()) {
        if (inner[i] == '\\' && i + 1 < inner.size()) {
            const char esc = inner[i + 1];
            switch (esc) {
                case 'n': literal_buf.push_back('\n'); break;
                case 'r': literal_buf.push_back('\r'); break;
                case 't': literal_buf.push_back('\t'); break;
                case '"': literal_buf.push_back('"'); break;
                case '\\': literal_buf.push_back('\\'); break;
                case '0': literal_buf.push_back('\0'); break;
                case '{': literal_buf.push_back('{'); break;
                case '}': literal_buf.push_back('}'); break;
                default: literal_buf.push_back(esc); break;
            }
            i += 2;
            continue;
        }

        if (inner[i] == '{') {
            flush_literal();
            ++i; // skip '{'
            const std::size_t expr_start = i;
            int depth = 1;
            bool in_str = false;
            while (i < inner.size() && depth > 0) {
                if (inner[i] == '"' && (i == 0 || inner[i - 1] != '\\')) {
                    in_str = !in_str;
                } else if (!in_str) {
                    if (inner[i] == '{') ++depth;
                    else if (inner[i] == '}') --depth;
                }
                if (depth > 0) ++i;
            }
            if (depth != 0) {
                diagnostics_.error(tok.span, "unterminated `{...}` in interpolated string", "add a matching `}`");
                return nullptr;
            }
            std::string raw_expr(inner.substr(expr_start, i - expr_start));
            ++i; // skip '}'

            // Unescape `\"` and `\\` inside `{...}` so `"has: {m.has(\"a\")}"` parses cleanly
            std::string expr_code;
            expr_code.reserve(raw_expr.size());
            for (std::size_t k = 0; k < raw_expr.size(); ++k) {
                if (raw_expr[k] == '\\' && k + 1 < raw_expr.size() &&
                    (raw_expr[k + 1] == '"' || raw_expr[k + 1] == '\\')) {
                    expr_code.push_back(raw_expr[k + 1]);
                    ++k;
                } else {
                    expr_code.push_back(raw_expr[k]);
                }
            }

            // Split optional format specifier: `{expr:spec}` (skipping `::` enum scope operator!)
            std::string fmt_spec;
            {
                int bdepth = 0;
                bool instr = false;
                for (std::size_t k = 0; k < expr_code.size(); ++k) {
                    const char ch = expr_code[k];
                    if (ch == '"' && (k == 0 || expr_code[k - 1] != '\\')) {
                        instr = !instr;
                    } else if (!instr) {
                        if (ch == '(' || ch == '[' || ch == '{') ++bdepth;
                        else if (ch == ')' || ch == ']' || ch == '}') --bdepth;
                        else if (ch == ':' && bdepth == 0) {
                            if (k + 1 < expr_code.size() && expr_code[k + 1] == ':') {
                                ++k; // skip `::`
                                continue;
                            }
                            fmt_spec = expr_code.substr(k + 1);
                            expr_code = expr_code.substr(0, k);
                            break;
                        }
                    }
                }
            }

            SourceFile sub_src(std::string(source_.name()), std::move(expr_code));
            DiagnosticEngine sub_diag;
            Lexer sub_lex(sub_src, sub_diag);
            const auto sub_toks = sub_lex.tokenize();
            Parser sub_parser(sub_src, sub_toks, sub_diag);
            auto sub_expr = sub_parser.parse_expression();
            if (sub_diag.has_errors() || !sub_expr) {
                diagnostics_.error(tok.span, "invalid expression inside string interpolation `{...}`");
                return nullptr;
            }
            parts.push_back(std::move(sub_expr));
            formats.push_back(std::move(fmt_spec));
            continue;
        }

        literal_buf.push_back(inner[i++]);
    }

    flush_literal();

    return std::make_unique<Expr>(Expr{
        .span = tok.span,
        .node = InterpolatedStringExpr{.parts = std::move(parts), .formats = std::move(formats)},
    });
}

ExprPtr Parser::parse_concurrency_expr(ConcurrencyKind kind) {
    const SourceSpan start_span = previous().span;
    if (!expect(TokenKind::LBrace, "expected `{` after `race`/`sync`")) {
        return nullptr;
    }

    std::vector<StmtPtr> branches;
    while (!check(TokenKind::RBrace) && !is_at_end()) {
        if (match(TokenKind::Semicolon)) {
            continue;
        }
        if (auto branch = parse_statement()) {
            branches.push_back(std::move(branch));
        } else {
            synchronize();
        }
    }

    if (!expect(TokenKind::RBrace, "expected `}` to close `race`/`sync` block")) {
        return nullptr;
    }

    return std::make_unique<Expr>(Expr{
        .span = merge_spans(start_span, previous().span),
        .node = ConcurrencyExpr{
            .kind = kind,
            .branches = std::move(branches),
        },
    });
}

} // namespace nox
