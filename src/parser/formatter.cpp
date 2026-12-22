#include "nox/formatter.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace nox {

namespace {

std::string_view trim_ws(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

/// Count net `{` / `}` delta on a single trimmed line while ignoring strings and comments.
void scan_brace_balance(
    std::string_view line,
    int& block_comment_depth,
    int& leading_closes,
    int& net_delta
) noexcept {
    leading_closes = 0;
    net_delta = 0;

    bool seen_code = false;
    bool in_string = false;
    std::size_t i = 0;
    while (i < line.size()) {
        const char c = line[i];
        const char next = (i + 1 < line.size()) ? line[i + 1] : '\0';

        if (block_comment_depth > 0) {
            if (c == '/' && next == '*') {
                ++block_comment_depth;
                i += 2;
            } else if (c == '*' && next == '/') {
                --block_comment_depth;
                i += 2;
            } else {
                ++i;
            }
            continue;
        }

        if (in_string) {
            if (c == '\\' && i + 1 < line.size()) {
                i += 2;
            } else if (c == '"') {
                in_string = false;
                ++i;
            } else {
                ++i;
            }
            continue;
        }

        if (c == '/' && next == '/') {
            break; // line comment
        }
        if (c == '/' && next == '*') {
            ++block_comment_depth;
            i += 2;
            continue;
        }
        if (c == '"') {
            in_string = true;
            seen_code = true;
            ++i;
            continue;
        }

        if (c == '}') {
            if (!seen_code) {
                ++leading_closes;
            }
            --net_delta;
            ++i;
            continue;
        }
        if (c == '{') {
            seen_code = true;
            ++net_delta;
            ++i;
            continue;
        }

        if (c != ' ' && c != '\t') {
            seen_code = true;
        }
        ++i;
    }
}

/// Normalize spacing outside strings and comments (e.g. `,` spacing, `{` spacing).
std::string normalize_inline_spacing(std::string_view line, int block_comment_depth) {
    if (block_comment_depth > 0 || line.starts_with("//") || line.starts_with("/*")) {
        return std::string(line);
    }

    std::string out;
    out.reserve(line.size() + 8);
    bool in_string = false;
    std::size_t i = 0;

    while (i < line.size()) {
        const char c = line[i];
        const char next = (i + 1 < line.size()) ? line[i + 1] : '\0';

        if (in_string) {
            out.push_back(c);
            if (c == '\\' && i + 1 < line.size()) {
                out.push_back(next);
                i += 2;
            } else {
                if (c == '"') in_string = false;
                ++i;
            }
            continue;
        }

        if (c == '/' && next == '/') {
            // Preserve comment verbatim; ensure single space before inline comment
            while (!out.empty() && out.back() == ' ') out.pop_back();
            if (!out.empty()) out += "  ";
            out.append(line.substr(i));
            break;
        }
        if (c == '"') {
            in_string = true;
            out.push_back(c);
            ++i;
            continue;
        }
        if (c == '\t') {
            if (out.empty() || out.back() != ' ') out.push_back(' ');
            ++i;
            continue;
        }
        if (c == ' ') {
            if (!out.empty() && out.back() != ' ' && out.back() != '(' && out.back() != '[') {
                out.push_back(' ');
            }
            ++i;
            continue;
        }
        if (c == ',') {
            while (!out.empty() && out.back() == ' ') out.pop_back();
            out.push_back(',');
            if (next != '\0' && next != ' ' && next != ')' && next != ']' && next != '}') {
                out.push_back(' ');
            }
            ++i;
            continue;
        }
        if (c == '{' && !out.empty() && out.back() != ' ' && out.back() != '(' && out.back() != '[' && out.back() != '{') {
            out.push_back(' ');
            out.push_back('{');
            ++i;
            continue;
        }

        out.push_back(c);
        ++i;
    }

    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

} // namespace

std::string format_source(std::string_view source) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start <= source.size()) {
        const std::size_t nl = source.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(source.substr(start));
            break;
        }
        lines.push_back(source.substr(start, nl - start));
        start = nl + 1;
    }

    std::string out;
    out.reserve(source.size() + 32);

    int indent_level = 0;
    int block_comment_depth = 0;
    bool prev_blank = true; // suppresses leading blank lines

    for (std::string_view raw : lines) {
        const std::string_view trimmed = trim_ws(raw);
        if (trimmed.empty()) {
            if (!prev_blank) {
                out.push_back('\n');
                prev_blank = true;
            }
            continue;
        }

        const int comment_before = block_comment_depth;
        int leading_closes = 0;
        int net_delta = 0;
        scan_brace_balance(trimmed, block_comment_depth, leading_closes, net_delta);

        const int line_indent = std::max(0, indent_level - leading_closes);
        out.append(static_cast<std::size_t>(line_indent) * 4, ' ');
        out += normalize_inline_spacing(trimmed, comment_before);
        out.push_back('\n');

        indent_level = std::max(0, indent_level + net_delta);
        prev_blank = false;
    }

    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') {
        out.pop_back();
    }
    return out;
}

} // namespace nox
