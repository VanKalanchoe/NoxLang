#pragma once

#include <string>
#include <string_view>

namespace nox {

/// Deterministically format NoxLang (`.noxl`) source code:
/// - Preserves all comments (`//` and `/* ... */`) and intentional blank lines
/// - Normalizes 4-space brace indentation (respecting strings and comments)
/// - Trims trailing whitespace, collapses runs of blank lines, and ensures a trailing newline
[[nodiscard]] std::string format_source(std::string_view source);

} // namespace nox
