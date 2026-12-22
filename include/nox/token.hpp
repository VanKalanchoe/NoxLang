#pragma once

#include <string>
#include <string_view>

#include "nox/source.hpp"

namespace nox {

enum class TokenKind {
    // Special
    EndOfFile,
    Invalid,

    // Identifiers & Literals
    Identifier,
    IntLiteral,
    FloatLiteral,
    StringLiteral,

    // Keywords — Declarations
    KwLet,
    KwVar,
    KwFunc,
    KwStruct,
    KwClass,
    KwComponent,
    KwEnum,
    KwInterface,
    KwSignal,
    KwOperator,
    KwDefer,
    KwModule,
    KwImport,

    // Keywords — Control Flow
    KwIf,
    KwElse,
    KwMatch,
    KwLoop,
    KwWhile,
    KwFor,
    KwIn,
    KwBreak,
    KwContinue,
    KwReturn,

    // Keywords — Structured Concurrency (Verse-inspired)
    KwRace,
    KwSync,
    KwRush,
    KwBranch,
    KwSpawn,
    KwAwait,

    // Keywords — Values, Types & Modifiers
    KwTrue,
    KwFalse,
    KwNone,
    KwSelf,
    KwAs,
    KwIs,
    KwPub,
    KwMut,

    // Delimiters & Punctuation
    LParen,      // (
    RParen,      // )
    LBrace,      // {
    RBrace,      // }
    LBracket,    // [
    RBracket,    // ]
    Comma,       // ,
    Colon,       // :
    ColonColon,  // ::
    Semicolon,   // ;
    Dot,         // .
    DotDot,      // ..
    Arrow,       // ->
    FatArrow,    // =>
    At,          // @
    Question,    // ?
    QuestionQuestion, // ??
    QuestionDot,      // ?.

    // Operators
    Plus,          // +
    Minus,         // -
    Star,          // *
    Slash,         // /
    Percent,       // %
    Equal,         // =
    PlusEqual,     // +=
    MinusEqual,    // -=
    StarEqual,     // *=
    SlashEqual,    // /=
    EqualEqual,    // ==
    BangEqual,     // !=
    Less,          // <
    LessEqual,     // <=
    Greater,       // >
    GreaterEqual,  // >=
    Bang,          // !
    AmpAmp,        // &&
    PipePipe,      // ||
};

struct Token {
    TokenKind kind = TokenKind::Invalid;
    SourceSpan span{};
    std::string_view lexeme;

    /// Populated for decoded string literals (unescaped text).
    std::string string_value;
    /// True if string literal contained unescaped `{expr}` interpolation segments.
    bool has_interpolation = false;
};

[[nodiscard]] constexpr std::string_view token_kind_name(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::EndOfFile: return "EndOfFile";
        case TokenKind::Invalid: return "Invalid";

        case TokenKind::Identifier: return "Identifier";
        case TokenKind::IntLiteral: return "IntLiteral";
        case TokenKind::FloatLiteral: return "FloatLiteral";
        case TokenKind::StringLiteral: return "StringLiteral";

        case TokenKind::KwLet: return "KwLet";
        case TokenKind::KwVar: return "KwVar";
        case TokenKind::KwFunc: return "KwFunc";
        case TokenKind::KwStruct: return "KwStruct";
        case TokenKind::KwClass: return "KwClass";
        case TokenKind::KwComponent: return "KwComponent";
        case TokenKind::KwEnum: return "KwEnum";
        case TokenKind::KwInterface: return "KwInterface";
        case TokenKind::KwSignal: return "KwSignal";
        case TokenKind::KwOperator: return "KwOperator";
        case TokenKind::KwDefer: return "KwDefer";
        case TokenKind::KwModule: return "KwModule";
        case TokenKind::KwImport: return "KwImport";

        case TokenKind::KwIf: return "KwIf";
        case TokenKind::KwElse: return "KwElse";
        case TokenKind::KwMatch: return "KwMatch";
        case TokenKind::KwLoop: return "KwLoop";
        case TokenKind::KwWhile: return "KwWhile";
        case TokenKind::KwFor: return "KwFor";
        case TokenKind::KwIn: return "KwIn";
        case TokenKind::KwBreak: return "KwBreak";
        case TokenKind::KwContinue: return "KwContinue";
        case TokenKind::KwReturn: return "KwReturn";

        case TokenKind::KwRace: return "KwRace";
        case TokenKind::KwSync: return "KwSync";
        case TokenKind::KwRush: return "KwRush";
        case TokenKind::KwBranch: return "KwBranch";
        case TokenKind::KwSpawn: return "KwSpawn";
        case TokenKind::KwAwait: return "KwAwait";

        case TokenKind::KwTrue: return "KwTrue";
        case TokenKind::KwFalse: return "KwFalse";
        case TokenKind::KwNone: return "KwNone";
        case TokenKind::KwSelf: return "KwSelf";
        case TokenKind::KwAs: return "KwAs";
        case TokenKind::KwIs: return "KwIs";
        case TokenKind::KwPub: return "KwPub";
        case TokenKind::KwMut: return "KwMut";

        case TokenKind::LParen: return "LParen";
        case TokenKind::RParen: return "RParen";
        case TokenKind::LBrace: return "LBrace";
        case TokenKind::RBrace: return "RBrace";
        case TokenKind::LBracket: return "LBracket";
        case TokenKind::RBracket: return "RBracket";
        case TokenKind::Comma: return "Comma";
        case TokenKind::Colon: return "Colon";
        case TokenKind::ColonColon: return "ColonColon";
        case TokenKind::Semicolon: return "Semicolon";
        case TokenKind::Dot: return "Dot";
        case TokenKind::DotDot: return "DotDot";
        case TokenKind::Arrow: return "Arrow";
        case TokenKind::FatArrow: return "FatArrow";
        case TokenKind::At: return "At";
        case TokenKind::Question: return "Question";
        case TokenKind::QuestionQuestion: return "QuestionQuestion";
        case TokenKind::QuestionDot: return "QuestionDot";

        case TokenKind::Plus: return "Plus";
        case TokenKind::Minus: return "Minus";
        case TokenKind::Star: return "Star";
        case TokenKind::Slash: return "Slash";
        case TokenKind::Percent: return "Percent";
        case TokenKind::Equal: return "Equal";
        case TokenKind::PlusEqual: return "PlusEqual";
        case TokenKind::MinusEqual: return "MinusEqual";
        case TokenKind::StarEqual: return "StarEqual";
        case TokenKind::SlashEqual: return "SlashEqual";
        case TokenKind::EqualEqual: return "EqualEqual";
        case TokenKind::BangEqual: return "BangEqual";
        case TokenKind::Less: return "Less";
        case TokenKind::LessEqual: return "LessEqual";
        case TokenKind::Greater: return "Greater";
        case TokenKind::GreaterEqual: return "GreaterEqual";
        case TokenKind::Bang: return "Bang";
        case TokenKind::AmpAmp: return "AmpAmp";
        case TokenKind::PipePipe: return "PipePipe";
    }
    return "Unknown";
}

} // namespace nox
