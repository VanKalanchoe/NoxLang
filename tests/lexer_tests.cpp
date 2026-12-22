#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <string>
#include <vector>

namespace {

std::vector<nox::Token> lex_ok(std::string code) {
    nox::SourceFile source("test.noxl", std::move(code));
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());
    return tokens;
}

} // namespace

TEST_CASE("Lexer handles keywords, identifiers, and curly-brace function", "[lexer]") {
    const auto tokens = lex_ok("func add(a: int, b: int) -> int { return a + b }");

    const std::vector<nox::TokenKind> expected = {
        nox::TokenKind::KwFunc,
        nox::TokenKind::Identifier,
        nox::TokenKind::LParen,
        nox::TokenKind::Identifier,
        nox::TokenKind::Colon,
        nox::TokenKind::Identifier,
        nox::TokenKind::Comma,
        nox::TokenKind::Identifier,
        nox::TokenKind::Colon,
        nox::TokenKind::Identifier,
        nox::TokenKind::RParen,
        nox::TokenKind::Arrow,
        nox::TokenKind::Identifier,
        nox::TokenKind::LBrace,
        nox::TokenKind::KwReturn,
        nox::TokenKind::Identifier,
        nox::TokenKind::Plus,
        nox::TokenKind::Identifier,
        nox::TokenKind::RBrace,
        nox::TokenKind::EndOfFile,
    };

    REQUIRE(tokens.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        REQUIRE(tokens[i].kind == expected[i]);
    }
}

TEST_CASE("Lexer handles integers, hex, binary, floats, and range operator", "[lexer]") {
    const auto tokens = lex_ok("42 1_000_000 0xFF 0b1010 3.14 1e-3 1..10");

    REQUIRE(tokens.size() == 10u);
    REQUIRE(tokens[0].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[1].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[2].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[3].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[4].kind == nox::TokenKind::FloatLiteral);
    REQUIRE(tokens[5].kind == nox::TokenKind::FloatLiteral);
    REQUIRE(tokens[6].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[7].kind == nox::TokenKind::DotDot);
    REQUIRE(tokens[8].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[9].kind == nox::TokenKind::EndOfFile);
}

TEST_CASE("Lexer decodes string literals with escapes", "[lexer]") {
    const auto tokens = lex_ok(R"("hello\n\"nox\"\\world")");

    REQUIRE(tokens.size() == 2u);
    REQUIRE(tokens[0].kind == nox::TokenKind::StringLiteral);
    REQUIRE(tokens[0].string_value == "hello\n\"nox\"\\world");
}

TEST_CASE("Lexer skips line comments and nested block comments", "[lexer]") {
    const auto tokens = lex_ok(
        "// top comment\n"
        "let x = /* outer /* nested */ still comment */ 99 // trailing\n"
    );

    REQUIRE(tokens.size() == 5u);
    REQUIRE(tokens[0].kind == nox::TokenKind::KwLet);
    REQUIRE(tokens[1].kind == nox::TokenKind::Identifier);
    REQUIRE(tokens[2].kind == nox::TokenKind::Equal);
    REQUIRE(tokens[3].kind == nox::TokenKind::IntLiteral);
    REQUIRE(tokens[4].kind == nox::TokenKind::EndOfFile);
}

TEST_CASE("Lexer handles Verse, GDScript, and C# hybrid tokens", "[lexer]") {
    const auto tokens = lex_ok(
        "@export var speed: float = 4.5\n"
        "signal on_hit(dmg: float)\n"
        "func patrol() <suspends> { race { await on_hit } }\n"
        "let e = find()? \n"
    );

    REQUIRE(tokens[0].kind == nox::TokenKind::At);
    REQUIRE(tokens[1].kind == nox::TokenKind::Identifier);
    REQUIRE(tokens[2].kind == nox::TokenKind::KwVar);

    bool saw_signal = false;
    bool saw_race = false;
    bool saw_await = false;
    bool saw_question = false;
    for (const auto& tok : tokens) {
        if (tok.kind == nox::TokenKind::KwSignal) saw_signal = true;
        if (tok.kind == nox::TokenKind::KwRace) saw_race = true;
        if (tok.kind == nox::TokenKind::KwAwait) saw_await = true;
        if (tok.kind == nox::TokenKind::Question) saw_question = true;
    }
    REQUIRE(saw_signal);
    REQUIRE(saw_race);
    REQUIRE(saw_await);
    REQUIRE(saw_question);
}

TEST_CASE("Lexer reports clean diagnostics on unterminated strings and bad chars", "[lexer][diagnostics]") {
    nox::SourceFile source("broken.noxl", "let a = \"oops\nlet b = x & y");
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();

    REQUIRE_FALSE(tokens.empty());
    REQUIRE(diag.has_errors());
    REQUIRE(diag.error_count() == 2u);

    const std::string rendered = diag.format_all(source);
    REQUIRE(rendered.find("broken.noxl:1:9") != std::string::npos);
    REQUIRE(rendered.find("unterminated string literal") != std::string::npos);
    REQUIRE(rendered.find("broken.noxl:2:11") != std::string::npos);
    REQUIRE(rendered.find("did you mean logical AND `&&`?") != std::string::npos);
}

TEST_CASE("Lexer reports unterminated nested block comments", "[lexer][diagnostics]") {
    nox::SourceFile source("comment.noxl", "/* outer /* inner */");
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    (void)lexer.tokenize();

    REQUIRE(diag.has_errors());
    REQUIRE(diag.error_count() == 1u);
}
