#include "nox/lsp.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "nox/formatter.hpp"
#include "nox/lexer.hpp"
#include "nox/module_loader.hpp"
#include "nox/parser.hpp"
#include "nox/sema.hpp"
#include "nox/source.hpp"

namespace nox {

namespace {

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned char>(c));
                } else {
                    out.push_back(c);
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::optional<std::string> extract_json_string(std::string_view json, std::string_view key, std::size_t start_pos = 0) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle, start_pos);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') return std::nullopt;
    ++pos;

    std::string result;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            switch (json[pos]) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case '/': result.push_back('/'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                default: result.push_back(json[pos]); break;
            }
        } else {
            result.push_back(json[pos]);
        }
        ++pos;
    }
    return result;
}

std::optional<std::size_t> extract_json_uint(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) ++pos;
    std::size_t end = pos;
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) ++end;
    if (end == pos) return std::nullopt;
    return static_cast<std::size_t>(std::stoull(std::string(json.substr(pos, end - pos))));
}

std::optional<std::string> extract_json_id(std::string_view json) {
    const std::string needle = "\"id\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::nullopt;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) ++pos;
    if (pos >= json.size()) return std::nullopt;
    if (json[pos] == '"') {
        const std::size_t end = json.find('"', pos + 1);
        if (end == std::string_view::npos) return std::nullopt;
        return std::string(json.substr(pos, end - pos + 1));
    }
    std::size_t end = pos;
    while (end < json.size() && (std::isdigit(static_cast<unsigned char>(json[end])) || json[end] == '-')) ++end;
    if (end == pos) return std::nullopt;
    return std::string(json.substr(pos, end - pos));
}

std::filesystem::path uri_to_path(std::string_view uri) {
    std::string s(uri);
    if (s.starts_with("file:///")) {
        s = s.substr(8);
    } else if (s.starts_with("file://")) {
        s = s.substr(7);
    }
    // Percent-decode common sequences like %3A -> ':' and %20 -> ' '
    std::string decoded;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const std::string hex = s.substr(i + 1, 2);
            char ch = static_cast<char>(std::strtol(hex.c_str(), nullptr, 16));
            decoded.push_back(ch);
            i += 2;
        } else {
            decoded.push_back(s[i]);
        }
    }
    return std::filesystem::path(decoded);
}

std::string path_to_uri(const std::filesystem::path& p) {
    std::string g = p.generic_string();
    if (!g.empty() && g.front() != '/') {
        return "file:///" + g;
    }
    return "file://" + g;
}

std::string word_at_position(const SourceFile& src, std::size_t zero_line, std::size_t zero_col) {
    const std::string_view line = src.line_text(zero_line + 1);
    if (line.empty()) return {};
    std::size_t col = std::min(zero_col, line.size() > 0 ? line.size() - 1 : 0);
    auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    if (!is_word(line[col]) && col > 0 && is_word(line[col - 1])) {
        --col;
    }
    if (!is_word(line[col])) return {};
    std::size_t start = col;
    while (start > 0 && is_word(line[start - 1])) --start;
    std::size_t end = col + 1;
    while (end < line.size() && is_word(line[end])) ++end;
    return std::string(line.substr(start, end - start));
}

struct SymbolEntry {
    std::string name;
    std::string signature;
    std::vector<std::string> params;
    std::string uri;
    LineCol start{};
    LineCol end{};
};

std::string format_func_sig(const FuncDeclStmt& f) {
    std::string out = "func " + f.name;
    if (!f.type_params.empty()) {
        out += "<";
        for (std::size_t i = 0; i < f.type_params.size(); ++i) {
            if (i > 0) out += ", ";
            out += f.type_params[i];
            if (auto cit = f.type_constraints.find(f.type_params[i]); cit != f.type_constraints.end() && !cit->second.empty()) {
                out += ": " + cit->second;
            }
        }
        out += ">";
    }
    out += "(";
    for (std::size_t i = 0; i < f.params.size(); ++i) {
        if (i > 0) out += ", ";
        out += f.params[i].name;
        if (f.params[i].type) out += ": " + f.params[i].type->name;
    }
    out += ")";
    for (const auto& eff : f.effects) out += " <" + eff + ">";
    if (f.return_type) out += " -> " + f.return_type->name;
    return out;
}

std::vector<std::string> format_func_params(const FuncDeclStmt& f) {
    std::vector<std::string> out;
    out.reserve(f.params.size());
    for (const auto& p : f.params) {
        std::string s = p.name;
        if (p.type) s += ": " + p.type->name;
        out.push_back(std::move(s));
    }
    return out;
}

void collect_symbols_from_program(
    const Program& prog,
    const SourceFile& src,
    const std::string& uri,
    std::vector<SymbolEntry>& out
) {
    for (const auto& stmt : prog.statements) {
        const auto s = src.locate(stmt->span.start);
        const auto e = src.locate(stmt->span.end());
        if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
            out.push_back({f->name, format_func_sig(*f), format_func_params(*f), uri, s, e});
        } else if (const auto* t = std::get_if<TypeDeclStmt>(&stmt->node)) {
            const char* kw = (t->kind == TypeDeclKind::Struct) ? "struct"
                           : (t->kind == TypeDeclKind::Component) ? "component" : "class";
            std::string sig = std::format("{} {}", kw, t->name);
            if (!t->interfaces.empty()) {
                sig += " : ";
                for (std::size_t i = 0; i < t->interfaces.size(); ++i) {
                    if (i > 0) sig += ", ";
                    sig += t->interfaces[i];
                }
            }
            out.push_back({t->name, std::move(sig), {}, uri, s, e});
        } else if (const auto* iface = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
            out.push_back({iface->name, std::format("interface {}", iface->name), {}, uri, s, e});
        } else if (const auto* en = std::get_if<EnumDeclStmt>(&stmt->node)) {
            out.push_back({en->name, std::format("enum {}", en->name), {}, uri, s, e});
        } else if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
            std::string sig = std::format("{} {}", v->is_mutable ? "var" : "let", v->name);
            if (v->type) sig += ": " + v->type->name;
            out.push_back({v->name, std::move(sig), {}, uri, s, e});
        }
    }
}

struct BuiltinSigInfo {
    std::string_view name;
    std::string_view signature;
    std::vector<std::string_view> params;
};

const std::vector<BuiltinSigInfo>& builtin_signatures() {
    static const std::vector<BuiltinSigInfo> kBuiltins = {
        {"print", "func print(args...) -> void", {"args..."}},
        {"str", "func str(x) -> string", {"x"}},
        {"len", "func len(x: string | [T] | Map<K, V>) -> int", {"x: string | [T] | Map<K, V>"}},
        {"sleep", "func sleep(seconds: float) <suspends> -> void", {"seconds: float"}},
        {"sqrt", "func sqrt(x: float) -> float", {"x: float"}},
        {"sin", "func sin(radians: float) -> float", {"radians: float"}},
        {"cos", "func cos(radians: float) -> float", {"radians: float"}},
        {"atan2", "func atan2(y: float, x: float) -> float", {"y: float", "x: float"}},
        {"clamp", "func clamp(val, lo, hi)", {"val", "lo", "hi"}},
        {"lerp", "func lerp(a: float, b: float, t: float) -> float", {"a: float", "b: float", "t: float"}},
        {"move_toward", "func move_toward(current: float, target: float, max_delta: float) -> float", {"current: float", "target: float", "max_delta: float"}},
        {"smoothstep", "func smoothstep(edge0: float, edge1: float, x: float) -> float", {"edge0: float", "edge1: float", "x: float"}},
        {"deg_to_rad", "func deg_to_rad(deg: float) -> float", {"deg: float"}},
        {"rad_to_deg", "func rad_to_deg(rad: float) -> float", {"rad: float"}},
        {"pow", "func pow(base: float, exp: float) -> float", {"base: float", "exp: float"}},
        {"abs", "func abs(x: int | float) -> int | float", {"x: int | float"}},
        {"min", "func min(a, b)", {"a", "b"}},
        {"max", "func max(a, b)", {"a", "b"}},
        {"floor", "func floor(x: float) -> float", {"x: float"}},
        {"ceil", "func ceil(x: float) -> float", {"x: float"}},
        {"round", "func round(x: float) -> float", {"x: float"}},
        {"rand_float", "func rand_float() -> float", {}},
        {"rand_int", "func rand_int(lo: int, hi: int) -> int", {"lo: int", "hi: int"}},
        {"seed_rand", "func seed_rand(seed: int) -> void", {"seed: int"}},
        {"to_json", "func to_json(value: T) -> string", {"value: T"}},
        {"from_json", "func from_json<T>(json: string) <decides> -> T", {"json: string"}},
    };
    return kBuiltins;
}

/// Parses an in-memory document AND loads its relative `import "..."` modules from disk.
struct AnalyzedDoc {
    std::unique_ptr<SourceFile> main_source;
    Program merged_program;
    std::vector<SymbolEntry> symbols;
    DiagnosticEngine diag;
};

AnalyzedDoc analyze_document(const std::string& uri, const std::string& text) {
    AnalyzedDoc doc;
    doc.main_source = std::make_unique<SourceFile>(uri, text);

    Lexer lexer(*doc.main_source, doc.diag);
    const auto tokens = lexer.tokenize();
    Parser parser(*doc.main_source, tokens, doc.diag);
    Program main_prog = parser.parse_program();

    collect_symbols_from_program(main_prog, *doc.main_source, uri, doc.symbols);

    // Resolve `import "..."` relative to the open document's directory on disk
    const auto main_path = uri_to_path(uri);
    for (const auto& stmt : main_prog.statements) {
        if (const auto* imp = std::get_if<ImportStmt>(&stmt->node)) {
            std::filesystem::path rel(imp->module_path);
            if (!rel.has_extension()) rel.replace_extension(".noxl");
            std::filesystem::path dep = main_path.parent_path() / rel;
            if (std::filesystem::exists(dep)) {
                DiagnosticEngine dep_diag;
                ModuleLoader loader;
                if (auto loaded = loader.load(dep, dep_diag)) {
                    const std::string dep_uri = path_to_uri(std::filesystem::weakly_canonical(dep));
                    collect_symbols_from_program(loaded->program, loaded->entry_source(), dep_uri, doc.symbols);
                    for (auto& dep_stmt : loaded->program.statements) {
                        doc.merged_program.statements.push_back(std::move(dep_stmt));
                    }
                }
            }
        }
    }

    for (auto& stmt : main_prog.statements) {
        if (!std::holds_alternative<ImportStmt>(stmt->node)) {
            doc.merged_program.statements.push_back(std::move(stmt));
        }
    }

    if (!doc.diag.has_errors()) {
        TypeChecker checker;
        (void)checker.check(doc.merged_program, doc.diag);
    }

    return doc;
}

} // namespace

LspServer::LspServer(std::istream& in, std::ostream& out) : in_(in), out_(out) {}

bool LspServer::read_message(std::string& payload) {
    std::size_t content_length = 0;
    std::string line;

    while (std::getline(in_, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        constexpr std::string_view kHeader = "Content-Length:";
        if (line.size() >= kHeader.size() && std::string_view(line).substr(0, kHeader.size()) == kHeader) {
            content_length = static_cast<std::size_t>(std::stoull(line.substr(kHeader.size())));
        }
    }

    if (content_length == 0 || !in_) return false;
    payload.resize(content_length);
    in_.read(payload.data(), static_cast<std::streamsize>(content_length));
    return static_cast<std::size_t>(in_.gcount()) == content_length;
}

void LspServer::send_message(const std::string& json_payload) {
    out_ << "Content-Length: " << json_payload.size() << "\r\n\r\n" << json_payload << std::flush;
}

void LspServer::publish_diagnostics(const std::string& uri, const std::string& text) {
    const AnalyzedDoc doc = analyze_document(uri, text);

    std::string items;
    const auto& all = doc.diag.diagnostics();
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (i > 0) items += ",";
        const auto& d = all[i];
        const auto start = doc.main_source->locate(d.span.start);
        const auto end = doc.main_source->locate(d.span.end());
        const int severity = (d.severity == DiagnosticSeverity::Error) ? 1
                           : (d.severity == DiagnosticSeverity::Warning) ? 2 : 3;

        std::string full_msg = d.message;
        if (!d.hint.empty()) {
            full_msg += " (hint: " + d.hint + ")";
        }

        items += std::format(
            "{{\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}},"
            "\"severity\":{},\"source\":\"noxlang\",\"message\":{}}}",
            start.line > 0 ? start.line - 1 : 0,
            start.column > 0 ? start.column - 1 : 0,
            end.line > 0 ? end.line - 1 : 0,
            end.column > 0 ? end.column - 1 : 0,
            severity,
            json_escape(full_msg)
        );
    }

    const std::string notif = std::format(
        "{{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
        "\"params\":{{\"uri\":{},\"diagnostics\":[{}]}}}}",
        json_escape(uri), items
    );
    send_message(notif);
}

std::string LspServer::build_document_symbols_json(const std::string& uri) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "[]";

    SourceFile source(uri, it->second);
    DiagnosticEngine diag;
    Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();

    std::string out = "[";
    bool first = true;
    auto add_sym = [&](const std::string& name, int kind, SourceSpan span) {
        if (!first) out += ",";
        first = false;
        const auto s = source.locate(span.start);
        const auto e = source.locate(span.end());
        out += std::format(
            "{{\"name\":{},\"kind\":{},\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}},"
            "\"selectionRange\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}}}}",
            json_escape(name), kind,
            s.line - 1, s.column - 1, e.line - 1, e.column - 1,
            s.line - 1, s.column - 1, e.line - 1, e.column - 1
        );
    };

    for (const auto& stmt : program.statements) {
        if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
            add_sym(f->name, 12, stmt->span);
        } else if (const auto* t = std::get_if<TypeDeclStmt>(&stmt->node)) {
            add_sym(t->name, t->kind == TypeDeclKind::Struct ? 23 : 5, stmt->span);
        } else if (const auto* iface = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
            add_sym(iface->name, 11, stmt->span);
        } else if (const auto* e = std::get_if<EnumDeclStmt>(&stmt->node)) {
            add_sym(e->name, 10, stmt->span);
        } else if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
            add_sym(v->name, 13, stmt->span);
        }
    }
    out += "]";
    return out;
}

std::string LspServer::build_hover_json(const std::string& uri, std::size_t line, std::size_t character) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "null";

    const AnalyzedDoc doc = analyze_document(uri, it->second);
    const std::string word = word_at_position(*doc.main_source, line, character);
    if (word.empty()) return "null";

    for (const auto& sym : doc.symbols) {
        if (sym.name == word) {
            const std::string md = std::format("```noxl\n{}\n```", sym.signature);
            return std::format("{{\"contents\":{{\"kind\":\"markdown\",\"value\":{}}}}}", json_escape(md));
        }
    }

    // Built-in hover documentation
    for (const auto& b : builtin_signatures()) {
        if (b.name == word) {
            const std::string md = std::format("```noxl\n{}\n```", b.signature);
            return std::format("{{\"contents\":{{\"kind\":\"markdown\",\"value\":{}}}}}", json_escape(md));
        }
    }

    return "null";
}

std::string LspServer::build_definition_json(const std::string& uri, std::size_t line, std::size_t character) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "null";

    const AnalyzedDoc doc = analyze_document(uri, it->second);
    const std::string word = word_at_position(*doc.main_source, line, character);
    if (word.empty()) return "null";

    for (const auto& sym : doc.symbols) {
        if (sym.name == word) {
            return std::format(
                "{{\"uri\":{},\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}}}}",
                json_escape(sym.uri),
                sym.start.line > 0 ? sym.start.line - 1 : 0,
                sym.start.column > 0 ? sym.start.column - 1 : 0,
                sym.end.line > 0 ? sym.end.line - 1 : 0,
                sym.end.column > 0 ? sym.end.column - 1 : 0
            );
        }
    }
    return "null";
}

std::string LspServer::build_completions_json(const std::string& uri) {
    struct Item {
        std::string label;
        int kind;
        std::string detail;
    };

    std::vector<Item> items = {
        {"func", 14, "Declare a function"},
        {"struct", 14, "Declare a stack value type"},
        {"class", 14, "Declare a GC reference type"},
        {"component", 14, "Declare an engine component"},
        {"interface", 14, "Declare an interface contract"},
        {"enum", 14, "Declare an enum type"},
        {"signal", 14, "Declare a first-class signal"},
        {"map", 14, "Verse-style map literal: map { k => v }"},
        {"Map", 7, "Map<K, V> dictionary type"},
        {"List", 7, "List<T> dynamic list type"},
        {"let", 14, "Immutable binding"},
        {"var", 14, "Mutable variable"},
        {"match", 14, "Exhaustive pattern match"},
        {"for", 14, "For-in loop"},
        {"while", 14, "While loop"},
        {"loop", 14, "Infinite loop"},
        {"if", 14, "Conditional expression"},
        {"else", 14, "Else branch"},
        {"return", 14, "Return from function"},
        {"import", 14, "Import another .noxl module"},
        {"race", 14, "Verse structured concurrency: first branch wins"},
        {"sync", 14, "Verse structured concurrency: wait for all branches"},
        {"rush", 14, "Verse structured concurrency: first finishes, others keep running"},
        {"branch", 14, "Verse structured concurrency: fire-and-forget scoped coroutine"},
        {"spawn", 14, "Launch a detached concurrent fiber"},
        {"defer", 14, "Run cleanup statement/block on scope exit"},
        {"await", 14, "Suspend until a signal fires"},
        {"none", 14, "Empty optional literal (T?)"},
        {"weak", 14, "Create a non-owning Weak<T> handle"},
        {"Weak", 7, "Weak<T> non-owning reference handle"},
        {"<decides>", 14, "Verse failable effect specifier"},
        {"<suspends>", 14, "Verse coroutine effect specifier"},
        {"<transacts>", 14, "Verse atomic rollback + failable effect specifier"},
        {"@export", 14, "Expose field to editor inspector"},
        {"@persistable", 14, "Mark struct/class safe for JSON persistence"},
        {"print", 3, "Built-in: print values"},
        {"str", 3, "Built-in: convert value to string"},
        {"len", 3, "Built-in: length of string, list, or map"},
        {"sleep", 3, "Built-in <suspends>: sleep for seconds"},
        {"to_json", 3, "Serialize @persistable value to JSON string"},
        {"from_json", 3, "Deserialize JSON string to T (<decides>)"},
        {"rand_float", 3, "Random float in [0.0, 1.0)"},
        {"rand_int", 3, "Random int in [lo, hi]"},
        {"seed_rand", 3, "Seed deterministic RNG: seed_rand(seed)"},
        {"sqrt", 3, "Math: square root"},
        {"sin", 3, "Math: sine (radians)"},
        {"cos", 3, "Math: cosine (radians)"},
        {"atan2", 3, "Math: atan2(y, x)"},
        {"clamp", 3, "Math: clamp(val, lo, hi)"},
        {"lerp", 3, "Math: linear interpolation lerp(a, b, t)"},
        {"move_toward", 3, "Math: move_toward(cur, target, max_delta)"},
        {"smoothstep", 3, "Math: smoothstep(edge0, edge1, x)"},
        {"deg_to_rad", 3, "Math: convert degrees to radians"},
        {"rad_to_deg", 3, "Math: convert radians to degrees"},
        {"pow", 3, "Math: power pow(base, exp)"},
        {"abs", 3, "Math: absolute value"},
        {"min", 3, "Math: minimum"},
        {"max", 3, "Math: maximum"},
        {"floor", 3, "Math: floor(x)"},
        {"ceil", 3, "Math: ceil(x)"},
        {"round", 3, "Math: round(x)"},
    };

    std::unordered_set<std::string> seen;
    for (const auto& it : items) seen.insert(it.label);

    if (auto doc_it = documents_.find(uri); doc_it != documents_.end()) {
        const AnalyzedDoc doc = analyze_document(uri, doc_it->second);
        for (const auto& sym : doc.symbols) {
            if (seen.insert(sym.name).second) {
                items.push_back({sym.name, 6, sym.signature});
            }
        }
    }

    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ",";
        out += std::format(
            "{{\"label\":{},\"kind\":{},\"detail\":{}}}",
            json_escape(items[i].label), items[i].kind, json_escape(items[i].detail)
        );
    }
    out += "]";
    return out;
}

std::string LspServer::build_formatting_json(const std::string& uri) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "[]";

    const std::string& original = it->second;
    const std::string formatted = format_source(original);
    if (formatted == original) return "[]";

    std::size_t end_line = 0;
    std::size_t end_col = 0;
    for (char c : original) {
        if (c == '\n') {
            ++end_line;
            end_col = 0;
        } else {
            ++end_col;
        }
    }

    return std::format(
        "[{{\"range\":{{\"start\":{{\"line\":0,\"character\":0}},\"end\":{{\"line\":{},\"character\":{}}}}},\"newText\":{}}}]",
        end_line, end_col, json_escape(formatted)
    );
}

std::string LspServer::build_signature_help_json(const std::string& uri, std::size_t line, std::size_t character) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "null";

    const AnalyzedDoc doc = analyze_document(uri, it->second);
    const std::string_view line_text = doc.main_source->line_text(line + 1);
    if (line_text.empty()) return "null";

    const std::size_t cursor = std::min(character, line_text.size());
    int paren_depth = 0;
    std::size_t active_param = 0;
    std::size_t open_paren = std::string_view::npos;
    for (std::size_t i = cursor; i > 0; --i) {
        const char c = line_text[i - 1];
        if (c == ')') {
            ++paren_depth;
        } else if (c == '(') {
            if (paren_depth == 0) {
                open_paren = i - 1;
                break;
            }
            --paren_depth;
        } else if (c == ',' && paren_depth == 0) {
            ++active_param;
        }
    }
    if (open_paren == std::string_view::npos) return "null";

    // Extract callee name before `(` (skipping optional `<T>` generic args)
    std::size_t name_end = open_paren;
    while (name_end > 0 && line_text[name_end - 1] == ' ') --name_end;
    if (name_end > 0 && line_text[name_end - 1] == '>') {
        int angle = 1;
        --name_end;
        while (name_end > 0 && angle > 0) {
            --name_end;
            if (line_text[name_end] == '>') ++angle;
            else if (line_text[name_end] == '<') --angle;
        }
    }
    std::size_t name_start = name_end;
    while (name_start > 0 && (std::isalnum(static_cast<unsigned char>(line_text[name_start - 1])) || line_text[name_start - 1] == '_')) {
        --name_start;
    }
    if (name_start == name_end) return "null";
    const std::string callee(line_text.substr(name_start, name_end - name_start));

    auto format_sig_response = [&](std::string_view label, const auto& params) -> std::string {
        std::string params_json = "[";
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (i > 0) params_json += ",";
            params_json += std::format("{{\"label\":{}}}", json_escape(params[i]));
        }
        params_json += "]";
        const std::size_t clamped_param = params.empty() ? 0 : std::min(active_param, params.size() - 1);
        return std::format(
            "{{\"signatures\":[{{\"label\":{},\"parameters\":{}}}],\"activeSignature\":0,\"activeParameter\":{}}}",
            json_escape(label), params_json, clamped_param
        );
    };

    for (const auto& sym : doc.symbols) {
        if (sym.name == callee && sym.signature.starts_with("func ")) {
            return format_sig_response(sym.signature, sym.params);
        }
    }
    for (const auto& b : builtin_signatures()) {
        if (b.name == callee) {
            return format_sig_response(b.signature, b.params);
        }
    }
    return "null";
}

std::string LspServer::build_rename_json(
    const std::string& uri,
    std::size_t line,
    std::size_t character,
    const std::string& new_name
) {
    auto it = documents_.find(uri);
    if (it == documents_.end() || new_name.empty()) return "null";

    SourceFile source(uri, it->second);
    const std::string target = word_at_position(source, line, character);
    if (target.empty()) return "null";

    DiagnosticEngine diag;
    Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();

    std::string edits = "[";
    bool first = true;
    for (const auto& tok : tokens) {
        if (tok.kind == TokenKind::Identifier && tok.lexeme == target) {
            if (!first) edits += ",";
            first = false;
            const auto s = source.locate(tok.span.start);
            const auto e = source.locate(tok.span.end());
            edits += std::format(
                "{{\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}},\"newText\":{}}}",
                s.line > 0 ? s.line - 1 : 0,
                s.column > 0 ? s.column - 1 : 0,
                e.line > 0 ? e.line - 1 : 0,
                e.column > 0 ? e.column - 1 : 0,
                json_escape(new_name)
            );
        }
    }
    edits += "]";
    if (first) return "null";
    return std::format("{{\"changes\":{{{}:{}}}}}", json_escape(uri), edits);
}

void LspServer::handle_message(const std::string& json) {
    const auto method = extract_json_string(json, "method");
    const auto id = extract_json_id(json);
    if (!method) return;

    if (*method == "initialize") {
        const std::string resp = std::format(
            "{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{{"
            "\"serverInfo\":{{\"name\":\"noxlang-lsp\",\"version\":\"0.2.0\"}},"
            "\"capabilities\":{{"
            "\"textDocumentSync\":1,"
            "\"hoverProvider\":true,"
            "\"definitionProvider\":true,"
            "\"documentSymbolProvider\":true,"
            "\"documentFormattingProvider\":true,"
            "\"renameProvider\":true,"
            "\"signatureHelpProvider\":{{\"triggerCharacters\":[\"(\",\",\"]}},"
            "\"completionProvider\":{{\"triggerCharacters\":[\".\",\":\",\"@\",\"<\"]}}"
            "}}}}}}",
            id.value_or("null")
        );
        send_message(resp);
        return;
    }

    if (*method == "shutdown") {
        shutdown_requested_ = true;
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":null}}", id.value_or("null")));
        return;
    }

    if (*method == "exit") {
        exit_requested_ = true;
        return;
    }

    if (*method == "textDocument/didOpen" || *method == "textDocument/didChange") {
        auto uri = extract_json_string(json, "uri");
        auto text = extract_json_string(json, "text");
        if (uri && text) {
            documents_[*uri] = *text;
            publish_diagnostics(*uri, *text);
        }
        return;
    }

    if (*method == "textDocument/didClose") {
        if (auto uri = extract_json_string(json, "uri")) {
            documents_.erase(*uri);
            send_message(std::format(
                "{{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
                "\"params\":{{\"uri\":{},\"diagnostics\":[]}}}}",
                json_escape(*uri)
            ));
        }
        return;
    }

    if (*method == "textDocument/documentSymbol" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_document_symbols_json(uri)));
        return;
    }

    if (*method == "textDocument/hover" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line").value_or(0);
        const auto ch = extract_json_uint(json, "character").value_or(0);
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_hover_json(uri, line, ch)));
        return;
    }

    if (*method == "textDocument/definition" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line").value_or(0);
        const auto ch = extract_json_uint(json, "character").value_or(0);
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_definition_json(uri, line, ch)));
        return;
    }

    if (*method == "textDocument/completion" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_completions_json(uri)));
        return;
    }

    if (*method == "textDocument/formatting" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_formatting_json(uri)));
        return;
    }

    if (*method == "textDocument/signatureHelp" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line").value_or(0);
        const auto ch = extract_json_uint(json, "character").value_or(0);
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_signature_help_json(uri, line, ch)));
        return;
    }

    if (*method == "textDocument/rename" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line").value_or(0);
        const auto ch = extract_json_uint(json, "character").value_or(0);
        const auto new_name = extract_json_string(json, "newName").value_or("");
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_rename_json(uri, line, ch, new_name)));
        return;
    }

    if (id) {
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":null}}", *id));
    }
}

int LspServer::run() {
    std::string payload;
    while (!exit_requested_ && read_message(payload)) {
        handle_message(payload);
    }
    return shutdown_requested_ ? 0 : 1;
}

} // namespace nox
