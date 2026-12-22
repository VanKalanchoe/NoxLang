#include "nox/lexer.hpp"

#include <cctype>
#include <format>
#include <unordered_map>

namespace nox {

namespace {

bool is_ident_start(char ch) noexcept {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalpha(u) != 0 || ch == '_';
}

bool is_ident_continue(char ch) noexcept {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '_';
}

bool is_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

bool is_hex_digit(char ch) noexcept {
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

bool is_bin_digit(char ch) noexcept {
    return ch == '0' || ch == '1';
}

TokenKind lookup_keyword(std::string_view word) {
    static const std::unordered_map<std::string_view, TokenKind> kKeywords = {
        {"let", TokenKind::KwLet},
        {"var", TokenKind::KwVar},
        {"func", TokenKind::KwFunc},
        {"struct", TokenKind::KwStruct},
        {"class", TokenKind::KwClass},
        {"component", TokenKind::KwComponent},
        {"enum", TokenKind::KwEnum},
        {"interface", TokenKind::KwInterface},
        {"signal", TokenKind::KwSignal},
        {"operator", TokenKind::KwOperator},
        {"defer", TokenKind::KwDefer},
        {"module", TokenKind::KwModule},
        {"import", TokenKind::KwImport},
        {"if", TokenKind::KwIf},
        {"else", TokenKind::KwElse},
        {"match", TokenKind::KwMatch},
        {"loop", TokenKind::KwLoop},
        {"while", TokenKind::KwWhile},
        {"for", TokenKind::KwFor},
        {"in", TokenKind::KwIn},
        {"break", TokenKind::KwBreak},
        {"continue", TokenKind::KwContinue},
        {"return", TokenKind::KwReturn},
        {"race", TokenKind::KwRace},
        {"sync", TokenKind::KwSync},
        {"rush", TokenKind::KwRush},
        {"branch", TokenKind::KwBranch},
        {"spawn", TokenKind::KwSpawn},
        {"await", TokenKind::KwAwait},
        {"true", TokenKind::KwTrue},
        {"false", TokenKind::KwFalse},
        {"none", TokenKind::KwNone},
        {"self", TokenKind::KwSelf},
        {"as", TokenKind::KwAs},
        {"is", TokenKind::KwIs},
        {"pub", TokenKind::KwPub},
        {"mut", TokenKind::KwMut},
    };

    if (auto it = kKeywords.find(word); it != kKeywords.end()) {
        return it->second;
    }
    return TokenKind::Identifier;
}

} // namespace

Lexer::Lexer(const SourceFile& source, DiagnosticEngine& diagnostics)
    : source_(source), diagnostics_(diagnostics), text_(source.content()) {}

bool Lexer::is_at_end() const noexcept {
    return pos_ >= text_.size();
}

char Lexer::peek(std::size_t lookahead) const noexcept {
    const std::size_t target = pos_ + lookahead;
    if (target >= text_.size()) {
        return '\0';
    }
    return text_[target];
}

char Lexer::advance() noexcept {
    return is_at_end() ? '\0' : text_[pos_++];
}

bool Lexer::match(char expected) noexcept {
    if (is_at_end() || text_[pos_] != expected) {
        return false;
    }
    ++pos_;
    return true;
}

void Lexer::skip_line_comment() {
    while (!is_at_end() && peek() != '\n') {
        advance();
    }
}

void Lexer::skip_block_comment(std::size_t comment_start) {
    // Supports nested block comments: /* outer /* inner */ outer */
    int depth = 1;
    while (!is_at_end() && depth > 0) {
        if (peek() == '/' && peek(1) == '*') {
            advance();
            advance();
            ++depth;
        } else if (peek() == '*' && peek(1) == '/') {
            advance();
            advance();
            --depth;
        } else {
            advance();
        }
    }

    if (depth > 0) {
        diagnostics_.error(
            SourceSpan{comment_start, 2},
            "unterminated block comment",
            "add a matching `*/` to close this comment"
        );
    }
}

void Lexer::skip_whitespace_and_comments() {
    while (!is_at_end()) {
        const char ch = peek();
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            advance();
        } else if (ch == '/' && peek(1) == '/') {
            advance();
            advance();
            skip_line_comment();
        } else if (ch == '/' && peek(1) == '*') {
            const std::size_t start = pos_;
            advance();
            advance();
            skip_block_comment(start);
        } else {
            break;
        }
    }
}

Token Lexer::make_token(TokenKind kind, std::size_t start) const noexcept {
    const SourceSpan span{start, pos_ - start};
    return Token{
        .kind = kind,
        .span = span,
        .lexeme = source_.slice(span),
        .string_value = {},
    };
}

Token Lexer::lex_identifier_or_keyword(std::size_t start) {
    while (!is_at_end() && is_ident_continue(peek())) {
        advance();
    }
    const std::string_view word = text_.substr(start, pos_ - start);
    return make_token(lookup_keyword(word), start);
}

Token Lexer::lex_number(std::size_t start) {
    // Handle 0x... (hex) and 0b... (binary) integers.
    if (text_[start] == '0' && (peek() == 'x' || peek() == 'X')) {
        advance();
        std::size_t digits = 0;
        while (!is_at_end() && (is_hex_digit(peek()) || peek() == '_')) {
            if (is_hex_digit(peek())) {
                ++digits;
            }
            advance();
        }
        if (digits == 0) {
            diagnostics_.error(SourceSpan{start, pos_ - start}, "invalid hexadecimal integer literal");
            return make_token(TokenKind::Invalid, start);
        }
        return make_token(TokenKind::IntLiteral, start);
    }

    if (text_[start] == '0' && (peek() == 'b' || peek() == 'B')) {
        advance();
        std::size_t digits = 0;
        while (!is_at_end() && (is_bin_digit(peek()) || peek() == '_')) {
            if (is_bin_digit(peek())) {
                ++digits;
            }
            advance();
        }
        if (digits == 0) {
            diagnostics_.error(SourceSpan{start, pos_ - start}, "invalid binary integer literal");
            return make_token(TokenKind::Invalid, start);
        }
        return make_token(TokenKind::IntLiteral, start);
    }

    // Decimal digits (allow '_' visual separators like 1_000_000)
    while (!is_at_end() && (is_digit(peek()) || peek() == '_')) {
        advance();
    }

    bool is_float = false;

    // Fractional part: only consume '.' if followed by a digit (so `1..10` stays Int + DotDot + Int)
    if (peek() == '.' && is_digit(peek(1))) {
        is_float = true;
        advance(); // consume '.'
        while (!is_at_end() && (is_digit(peek()) || peek() == '_')) {
            advance();
        }
    }

    // Optional scientific exponent: e.g. 1e-3, 2.5E+10
    if (peek() == 'e' || peek() == 'E') {
        is_float = true;
        advance();
        if (peek() == '+' || peek() == '-') {
            advance();
        }
        std::size_t exp_digits = 0;
        while (!is_at_end() && (is_digit(peek()) || peek() == '_')) {
            if (is_digit(peek())) {
                ++exp_digits;
            }
            advance();
        }
        if (exp_digits == 0) {
            diagnostics_.error(SourceSpan{start, pos_ - start}, "expected exponent digits in float literal");
            return make_token(TokenKind::Invalid, start);
        }
    }

    return make_token(is_float ? TokenKind::FloatLiteral : TokenKind::IntLiteral, start);
}

Token Lexer::lex_string(std::size_t start) {
    std::string decoded;
    bool has_interp = false;
    while (!is_at_end() && peek() != '"') {
        const char ch = advance();
        if (ch == '\n') {
            diagnostics_.error(
                SourceSpan{start, pos_ - start - 1},
                "unterminated string literal",
                "strings cannot span raw newlines; add a closing `\"` or use `\\n`"
            );
            return make_token(TokenKind::Invalid, start);
        }

        if (ch == '\\') {
            if (is_at_end()) {
                break;
            }
            const std::size_t esc_start = pos_ - 1;
            const char esc = advance();
            switch (esc) {
                case 'n': decoded.push_back('\n'); break;
                case 'r': decoded.push_back('\r'); break;
                case 't': decoded.push_back('\t'); break;
                case '"': decoded.push_back('"'); break;
                case '\\': decoded.push_back('\\'); break;
                case '0': decoded.push_back('\0'); break;
                case '{': decoded.push_back('{'); break;
                case '}': decoded.push_back('}'); break;
                default:
                    diagnostics_.error(
                        SourceSpan{esc_start, 2},
                        std::format("unknown escape sequence `\\{}`", esc)
                    );
                    break;
            }
        } else {
            if (ch == '{') {
                has_interp = true;
            }
            decoded.push_back(ch);
        }
    }

    if (is_at_end()) {
        diagnostics_.error(
            SourceSpan{start, pos_ - start},
            "unterminated string literal",
            "add a closing `\"`"
        );
        return make_token(TokenKind::Invalid, start);
    }

    advance(); // consume closing '"'
    Token tok = make_token(TokenKind::StringLiteral, start);
    tok.string_value = std::move(decoded);
    tok.has_interpolation = has_interp;
    return tok;
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;

    while (true) {
        skip_whitespace_and_comments();

        if (is_at_end()) {
            tokens.push_back(Token{
                .kind = TokenKind::EndOfFile,
                .span = SourceSpan{pos_, 0},
                .lexeme = {},
                .string_value = {},
            });
            break;
        }

        const std::size_t start = pos_;
        const char ch = advance();

        if (is_ident_start(ch)) {
            tokens.push_back(lex_identifier_or_keyword(start));
            continue;
        }

        if (is_digit(ch)) {
            tokens.push_back(lex_number(start));
            continue;
        }

        switch (ch) {
            case '"': tokens.push_back(lex_string(start)); break;

            // Single-character delimiters
            case '(': tokens.push_back(make_token(TokenKind::LParen, start)); break;
            case ')': tokens.push_back(make_token(TokenKind::RParen, start)); break;
            case '{': tokens.push_back(make_token(TokenKind::LBrace, start)); break;
            case '}': tokens.push_back(make_token(TokenKind::RBrace, start)); break;
            case '[': tokens.push_back(make_token(TokenKind::LBracket, start)); break;
            case ']': tokens.push_back(make_token(TokenKind::RBracket, start)); break;
            case ',': tokens.push_back(make_token(TokenKind::Comma, start)); break;
            case ';': tokens.push_back(make_token(TokenKind::Semicolon, start)); break;
            case '@': tokens.push_back(make_token(TokenKind::At, start)); break;
            case '?':
                if (match('?')) {
                    tokens.push_back(make_token(TokenKind::QuestionQuestion, start));
                } else if (match('.')) {
                    tokens.push_back(make_token(TokenKind::QuestionDot, start));
                } else {
                    tokens.push_back(make_token(TokenKind::Question, start));
                }
                break;
            case '%': tokens.push_back(make_token(TokenKind::Percent, start)); break;

            // 1- or 2-character tokens
            case ':':
                tokens.push_back(make_token(match(':') ? TokenKind::ColonColon : TokenKind::Colon, start));
                break;
            case '.':
                tokens.push_back(make_token(match('.') ? TokenKind::DotDot : TokenKind::Dot, start));
                break;
            case '+':
                tokens.push_back(make_token(match('=') ? TokenKind::PlusEqual : TokenKind::Plus, start));
                break;
            case '-':
                if (match('>')) {
                    tokens.push_back(make_token(TokenKind::Arrow, start));
                } else if (match('=')) {
                    tokens.push_back(make_token(TokenKind::MinusEqual, start));
                } else {
                    tokens.push_back(make_token(TokenKind::Minus, start));
                }
                break;
            case '*':
                tokens.push_back(make_token(match('=') ? TokenKind::StarEqual : TokenKind::Star, start));
                break;
            case '/':
                tokens.push_back(make_token(match('=') ? TokenKind::SlashEqual : TokenKind::Slash, start));
                break;
            case '=':
                if (match('=')) {
                    tokens.push_back(make_token(TokenKind::EqualEqual, start));
                } else if (match('>')) {
                    tokens.push_back(make_token(TokenKind::FatArrow, start));
                } else {
                    tokens.push_back(make_token(TokenKind::Equal, start));
                }
                break;
            case '!':
                tokens.push_back(make_token(match('=') ? TokenKind::BangEqual : TokenKind::Bang, start));
                break;
            case '<':
                tokens.push_back(make_token(match('=') ? TokenKind::LessEqual : TokenKind::Less, start));
                break;
            case '>':
                tokens.push_back(make_token(match('=') ? TokenKind::GreaterEqual : TokenKind::Greater, start));
                break;
            case '&':
                if (match('&')) {
                    tokens.push_back(make_token(TokenKind::AmpAmp, start));
                } else {
                    diagnostics_.error(
                        SourceSpan{start, 1},
                        "unexpected character `&`",
                        "did you mean logical AND `&&`?"
                    );
                    tokens.push_back(make_token(TokenKind::Invalid, start));
                }
                break;
            case '|':
                if (match('|')) {
                    tokens.push_back(make_token(TokenKind::PipePipe, start));
                } else {
                    diagnostics_.error(
                        SourceSpan{start, 1},
                        "unexpected character `|`",
                        "did you mean logical OR `||`?"
                    );
                    tokens.push_back(make_token(TokenKind::Invalid, start));
                }
                break;

            default:
                diagnostics_.error(
                    SourceSpan{start, 1},
                    std::format("unexpected character `{}`", ch)
                );
                tokens.push_back(make_token(TokenKind::Invalid, start));
                break;
        }
    }

    return tokens;
}

} // namespace nox
