#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace nox {

/// Byte range [start, start + length) within a SourceFile.
struct SourceSpan {
    std::size_t start = 0;
    std::size_t length = 0;

    [[nodiscard]] constexpr std::size_t end() const noexcept {
        return start + length;
    }
};

/// 1-based human-readable line and column position.
struct LineCol {
    std::size_t line = 1;
    std::size_t column = 1;
};

/// Owns a loaded `.noxl` source buffer and maps byte offsets to line/column coordinates.
class SourceFile {
public:
    SourceFile(std::string name, std::string content);

    [[nodiscard]] std::string_view name() const noexcept { return name_; }
    [[nodiscard]] std::string_view content() const noexcept { return content_; }

    /// Slice the source text covered by `span` (clamped safely to bounds).
    [[nodiscard]] std::string_view slice(SourceSpan span) const noexcept;

    /// Convert a byte offset into 1-based line and column coordinates.
    [[nodiscard]] LineCol locate(std::size_t offset) const noexcept;

    /// Return the raw text of a 1-based line (without trailing newline).
    [[nodiscard]] std::string_view line_text(std::size_t one_based_line) const noexcept;

private:
    std::string name_;
    std::string content_;
    std::vector<std::size_t> line_starts_;
};

enum class DiagnosticSeverity {
    Error,
    Warning,
    Note,
};

struct Diagnostic {
    DiagnosticSeverity severity = DiagnosticSeverity::Error;
    SourceSpan span{};
    std::string message;
    std::string hint;
};

/// Collects compiler errors/warnings and renders readable source-underlined messages.
class DiagnosticEngine {
public:
    void report(DiagnosticSeverity severity, SourceSpan span, std::string message, std::string hint = {});
    void error(SourceSpan span, std::string message, std::string hint = {});
    void warning(SourceSpan span, std::string message, std::string hint = {});

    [[nodiscard]] bool has_errors() const noexcept { return error_count_ > 0; }
    [[nodiscard]] std::size_t error_count() const noexcept { return error_count_; }
    [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const noexcept { return diagnostics_; }

    void clear() noexcept;

    /// Format a single diagnostic with file:line:col, source line, and caret underline.
    [[nodiscard]] static std::string format(const SourceFile& source, const Diagnostic& diag);

    /// Format all collected diagnostics for `source`.
    [[nodiscard]] std::string format_all(const SourceFile& source) const;

private:
    std::vector<Diagnostic> diagnostics_;
    std::size_t error_count_ = 0;
};

} // namespace nox
