#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "nox/source.hpp"
#include "nox/token.hpp"

namespace nox {

/// Converts a `.noxl` SourceFile into a flat stream of Tokens ending with EndOfFile.
class Lexer {
public:
    Lexer(const SourceFile& source, DiagnosticEngine& diagnostics);

    /// Lex the entire source file into tokens. Continues past lexical errors to report as many issues as possible.
    [[nodiscard]] std::vector<Token> tokenize();

private:
    [[nodiscard]] bool is_at_end() const noexcept;
    [[nodiscard]] char peek(std::size_t lookahead = 0) const noexcept;
    char advance() noexcept;
    bool match(char expected) noexcept;

    void skip_whitespace_and_comments();
    void skip_line_comment();
    void skip_block_comment(std::size_t comment_start);

    [[nodiscard]] Token make_token(TokenKind kind, std::size_t start) const noexcept;
    [[nodiscard]] Token lex_identifier_or_keyword(std::size_t start);
    [[nodiscard]] Token lex_number(std::size_t start);
    [[nodiscard]] Token lex_string(std::size_t start);

    const SourceFile& source_;
    DiagnosticEngine& diagnostics_;
    std::string_view text_;
    std::size_t pos_ = 0;
};

} // namespace nox
