#include "nox/formatter.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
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

bool ends_with_keyword(std::string_view code, std::string_view kw) noexcept {
    if (code.size() < kw.size()) return false;
    if (code.substr(code.size() - kw.size()) != kw) return false;
    if (code.size() == kw.size()) return true;
    const char prev = code[code.size() - kw.size() - 1];
    return !std::isalnum(static_cast<unsigned char>(prev)) && prev != '_';
}

/// If `line` ends with an unclosed block-opening `{` (outside strings/comments),
/// returns its byte index and the optional trailing `// comment` start index.
struct TrailingOpenBrace {
    std::size_t brace_pos = std::string_view::npos;
    std::size_t comment_pos = std::string_view::npos;
};

std::optional<TrailingOpenBrace> find_allman_split_brace(std::string_view line) noexcept {
    bool in_string = false;
    int brace_balance = 0;
    std::size_t last_open = std::string_view::npos;
    std::size_t comment_pos = std::string_view::npos;
    std::size_t last_code = std::string_view::npos;

    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        const char next = (i + 1 < line.size()) ? line[i + 1] : '\0';
        if (in_string) {
            if (c == '\\' && i + 1 < line.size()) ++i;
            else if (c == '"') in_string = false;
            last_code = i;
            continue;
        }
        if (c == '/' && next == '/') {
            comment_pos = i;
            break;
        }
        if (c == '/' && next == '*') {
            return std::nullopt;
        }
        if (c == '"') {
            in_string = true;
            last_code = i;
            continue;
        }
        if (c == '{') {
            ++brace_balance;
            last_open = i;
            last_code = i;
        } else if (c == '}') {
            --brace_balance;
            last_code = i;
        } else if (c != ' ' && c != '\t') {
            last_code = i;
        }
    }

    if (brace_balance <= 0 || last_open == std::string_view::npos || last_open != last_code) {
        return std::nullopt;
    }

    const std::string_view before = trim_ws(line.substr(0, last_open));
    // Already on its own line (`{`), or inline map literal (`map {`), or inline lambda argument (`... => {`)
    if (before.empty() || ends_with_keyword(before, "map")) {
        return std::nullopt;
    }
    return TrailingOpenBrace{last_open, comment_pos};
}

/// Expand a single trimmed line into Allman-style logical lines:
/// - `} else {`       -> `}`, `else`, `{`
/// - `func main() {`  -> `func main()`, `{`
void expand_allman_lines(std::string_view trimmed, int comment_before, std::vector<std::string>& out_lines) {
    if (comment_before > 0 || trimmed.starts_with("//") || trimmed.starts_with("/*")) {
        out_lines.emplace_back(trimmed);
        return;
    }

    std::string_view work = trimmed;

    // Split `} else ...` into `}` followed by `else ...` (only if `}` is followed by non-comment code)
    if (work.size() > 1 && work.front() == '}') {
        const std::string_view rest = trim_ws(work.substr(1));
        if (!rest.empty() && !rest.starts_with("//") && !rest.starts_with("/*") &&
            !rest.starts_with(",") && !rest.starts_with(")") && !rest.starts_with(";") && !rest.starts_with("}")) {
            out_lines.emplace_back("}");
            work = rest;
        }
    }

    if (auto split = find_allman_split_brace(work)) {
        const std::string_view header = trim_ws(work.substr(0, split->brace_pos));
        out_lines.emplace_back(header);
        if (split->comment_pos != std::string_view::npos) {
            out_lines.push_back("{  " + std::string(trim_ws(work.substr(split->comment_pos))));
        } else {
            out_lines.emplace_back("{");
        }
        return;
    }

    out_lines.emplace_back(work);
}

} // namespace

std::string format_source(std::string_view source) {
    std::vector<std::string_view> raw_lines;
    std::size_t start = 0;
    while (start <= source.size()) {
        const std::size_t nl = source.find('\n', start);
        if (nl == std::string_view::npos) {
            raw_lines.push_back(source.substr(start));
            break;
        }
        raw_lines.push_back(source.substr(start, nl - start));
        start = nl + 1;
    }

    std::string out;
    out.reserve(source.size() + 64);

    int indent_level = 0;
    int block_comment_depth = 0;
    bool prev_blank = true; // suppresses leading blank lines

    std::vector<std::string> logical_lines;
    for (std::string_view raw : raw_lines) {
        const std::string_view trimmed = trim_ws(raw);
        if (trimmed.empty()) {
            if (!prev_blank) {
                out.push_back('\n');
                prev_blank = true;
            }
            continue;
        }

        logical_lines.clear();
        expand_allman_lines(trimmed, block_comment_depth, logical_lines);

        for (const std::string& piece : logical_lines) {
            const int comment_before = block_comment_depth;
            int leading_closes = 0;
            int net_delta = 0;
            scan_brace_balance(piece, block_comment_depth, leading_closes, net_delta);

            const int line_indent = std::max(0, indent_level - leading_closes);
            out.append(static_cast<std::size_t>(line_indent) * 4, ' ');
            out += normalize_inline_spacing(piece, comment_before);
            out.push_back('\n');

            indent_level = std::max(0, indent_level + net_delta);
            prev_blank = false;
        }
    }

    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') {
        out.pop_back();
    }
    return out;
}

} // namespace nox
