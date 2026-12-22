#include "nox/source.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace nox {

SourceFile::SourceFile(std::string name, std::string content)
    : name_(std::move(name)), content_(std::move(content)) {
    line_starts_.push_back(0);
    for (std::size_t i = 0; i < content_.size(); ++i) {
        if (content_[i] == '\n') {
            line_starts_.push_back(i + 1);
        }
    }
}

std::string_view SourceFile::slice(SourceSpan span) const noexcept {
    if (span.start >= content_.size()) {
        return {};
    }
    const std::size_t max_len = content_.size() - span.start;
    return std::string_view(content_).substr(span.start, std::min(span.length, max_len));
}

LineCol SourceFile::locate(std::size_t offset) const noexcept {
    const std::size_t clamped = std::min(offset, content_.size());
    auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), clamped);
    const std::size_t line_index =
        (it == line_starts_.begin()) ? 0 : static_cast<std::size_t>(it - line_starts_.begin() - 1);
    const std::size_t line_start = line_starts_[line_index];
    return LineCol{
        .line = line_index + 1,
        .column = (clamped - line_start) + 1,
    };
}

std::string_view SourceFile::line_text(std::size_t one_based_line) const noexcept {
    if (one_based_line == 0 || one_based_line > line_starts_.size()) {
        return {};
    }
    const std::size_t idx = one_based_line - 1;
    const std::size_t start = line_starts_[idx];
    std::size_t end = (idx + 1 < line_starts_.size()) ? line_starts_[idx + 1] : content_.size();

    while (end > start && (content_[end - 1] == '\n' || content_[end - 1] == '\r')) {
        --end;
    }
    return std::string_view(content_).substr(start, end - start);
}

void DiagnosticEngine::report(DiagnosticSeverity severity, SourceSpan span, std::string message, std::string hint) {
    if (severity == DiagnosticSeverity::Error) {
        ++error_count_;
    }
    diagnostics_.push_back(Diagnostic{
        .severity = severity,
        .span = span,
        .message = std::move(message),
        .hint = std::move(hint),
    });
}

void DiagnosticEngine::error(SourceSpan span, std::string message, std::string hint) {
    report(DiagnosticSeverity::Error, span, std::move(message), std::move(hint));
}

void DiagnosticEngine::warning(SourceSpan span, std::string message, std::string hint) {
    report(DiagnosticSeverity::Warning, span, std::move(message), std::move(hint));
}

void DiagnosticEngine::clear() noexcept {
    diagnostics_.clear();
    error_count_ = 0;
}

std::string DiagnosticEngine::format(const SourceFile& source, const Diagnostic& diag) {
    const char* label = "error";
    switch (diag.severity) {
        case DiagnosticSeverity::Error: label = "error"; break;
        case DiagnosticSeverity::Warning: label = "warning"; break;
        case DiagnosticSeverity::Note: label = "note"; break;
    }

    const LineCol loc = source.locate(diag.span.start);
    const std::string_view line = source.line_text(loc.line);
    const std::string line_num_str = std::to_string(loc.line);
    const std::string gutter_pad(line_num_str.size(), ' ');

    // Clamp caret underline so it stays within the single line cleanly.
    const std::size_t caret_offset = (loc.column > 0) ? (loc.column - 1) : 0;
    const std::size_t remaining_on_line = (caret_offset < line.size()) ? (line.size() - caret_offset) : 1;
    const std::size_t caret_len = std::max<std::size_t>(1, std::min(diag.span.length, remaining_on_line));

    std::string out = std::format(
        "{}: {}\n"
        "{} --> {}:{}:{}\n"
        "{} |\n"
        "{} | {}\n"
        "{} | {}{}\n",
        label, diag.message,
        gutter_pad, source.name(), loc.line, loc.column,
        gutter_pad,
        line_num_str, line,
        gutter_pad, std::string(caret_offset, ' '), std::string(caret_len, '^')
    );

    if (!diag.hint.empty()) {
        out += std::format("{} = hint: {}\n", gutter_pad, diag.hint);
    }
    return out;
}

std::string DiagnosticEngine::format_all(const SourceFile& source) const {
    std::string out;
    for (const auto& diag : diagnostics_) {
        out += format(source, diag);
    }
    return out;
}

} // namespace nox
