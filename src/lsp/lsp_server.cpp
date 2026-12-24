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
    if (s.starts_with("file://")) {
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
    // Normalize accidental extra leading slashes (e.g. `file:////home/...` -> `/home/...`)
    while (decoded.size() >= 2 && decoded[0] == '/' && decoded[1] == '/') {
        decoded.erase(decoded.begin());
    }
    // On Windows, `file:///C:/foo` decodes to `/C:/foo` -> strip leading `/` before drive letter.
    // On POSIX (Linux/macOS), `file:///home/foo` decodes to `/home/foo` -> preserve leading `/`.
    if (decoded.size() >= 3 && decoded[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':') {
        decoded.erase(decoded.begin());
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
    std::string owner_type; // empty for top-level symbols; class/struct/component/interface name for members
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
            out.push_back({f->name, {}, format_func_sig(*f), format_func_params(*f), uri, s, e});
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
            out.push_back({t->name, {}, std::move(sig), {}, uri, s, e});
            for (const auto& m : t->methods) {
                if (m.name.starts_with("__op_")) continue;
                const auto ms = (m.span.length > 0 || m.span.start > 0) ? src.locate(m.span.start) : s;
                const auto me = (m.span.length > 0 || m.span.start > 0) ? src.locate(m.span.end()) : e;
                out.push_back({m.name, t->name, std::format("({}) {}", t->name, format_func_sig(m)), format_func_params(m), uri, ms, me});
            }
            for (const auto& fld : t->fields) {
                const auto fs = (fld.span.length > 0 || fld.span.start > 0) ? src.locate(fld.span.start) : s;
                const auto fe = (fld.span.length > 0 || fld.span.start > 0) ? src.locate(fld.span.end()) : e;
                out.push_back({fld.name, t->name, std::format("{} {}.{}: {}", fld.is_mutable ? "var" : "let", t->name, fld.name, fld.type.name), {}, uri, fs, fe});
            }
            for (const auto& sdecl : t->signals) {
                const auto ss = (sdecl.span.length > 0 || sdecl.span.start > 0) ? src.locate(sdecl.span.start) : s;
                const auto se = (sdecl.span.length > 0 || sdecl.span.start > 0) ? src.locate(sdecl.span.end()) : e;
                out.push_back({sdecl.name, t->name, std::format("signal {}.{}", t->name, sdecl.name), {}, uri, ss, se});
            }
        } else if (const auto* iface = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
            out.push_back({iface->name, {}, std::format("interface {}", iface->name), {}, uri, s, e});
            for (const auto& m : iface->methods) {
                const auto ms = (m.span.length > 0 || m.span.start > 0) ? src.locate(m.span.start) : s;
                const auto me = (m.span.length > 0 || m.span.start > 0) ? src.locate(m.span.end()) : e;
                std::string msig = std::format("({}) func {}(", iface->name, m.name);
                for (std::size_t i = 0; i < m.params.size(); ++i) {
                    if (i > 0) msig += ", ";
                    msig += m.params[i].name;
                    if (m.params[i].type) msig += ": " + m.params[i].type->name;
                }
                msig += ")";
                if (m.return_type) msig += " -> " + m.return_type->name;
                out.push_back({m.name, iface->name, std::move(msig), {}, uri, ms, me});
            }
        } else if (const auto* en = std::get_if<EnumDeclStmt>(&stmt->node)) {
            out.push_back({en->name, {}, std::format("enum {}", en->name), {}, uri, s, e});
        } else if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
            std::string sig = std::format("{} {}", v->is_mutable ? "var" : "let", v->name);
            if (v->type) sig += ": " + v->type->name;
            out.push_back({v->name, {}, std::move(sig), {}, uri, s, e});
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
    std::vector<std::pair<std::string, std::string>> imported_files; // (uri, text)
    DiagnosticEngine diag;
};

AnalyzedDoc analyze_document(const std::string& uri, const std::string& text, bool run_typecheck = true) {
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
                    doc.imported_files.emplace_back(dep_uri, loaded->entry_source().content());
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

    if (run_typecheck && !doc.diag.has_errors()) {
        TypeChecker checker;
        (void)checker.check(doc.merged_program, doc.diag);
    }

    return doc;
}

std::string type_expr_base_name(const TypeExpr& te) {
    if (te.is_list) return "List";
    if (te.is_map) return "Map";
    if (te.name == "Weak" || te.name.starts_with("Weak<")) return "Weak";
    return te.name;
}

std::string infer_expr_type_name(const Expr& expr, const std::unordered_map<std::string, std::string>& env) {
    if (std::holds_alternative<StringLiteralExpr>(expr.node) ||
        std::holds_alternative<InterpolatedStringExpr>(expr.node)) {
        return "string";
    }
    if (std::holds_alternative<IntLiteralExpr>(expr.node)) return "int";
    if (std::holds_alternative<FloatLiteralExpr>(expr.node)) return "float";
    if (std::holds_alternative<BoolLiteralExpr>(expr.node)) return "bool";
    if (std::holds_alternative<ListLiteralExpr>(expr.node)) return "List";
    if (std::holds_alternative<MapLiteralExpr>(expr.node)) return "Map";
    if (const auto* id = std::get_if<IdentifierExpr>(&expr.node)) {
        if (auto it = env.find(id->name); it != env.end()) return it->second;
    }
    if (const auto* call = std::get_if<CallExpr>(&expr.node)) {
        if (const auto* cid = std::get_if<IdentifierExpr>(&call->callee->node)) {
            if (cid->name == "weak" || cid->name == "Weak") return "Weak";
            return cid->name; // Struct/class constructor `Hero(...)` or `Vec2(...)`
        }
    }
    return {};
}

void collect_block_var_types(const BlockExpr& blk, std::unordered_map<std::string, std::string>& env) {
    for (const auto& s : blk.statements) {
        if (const auto* v = std::get_if<VarDeclStmt>(&s->node)) {
            if (v->type) {
                env[v->name] = type_expr_base_name(*v->type);
            } else if (v->initializer) {
                if (std::string t = infer_expr_type_name(*v->initializer, env); !t.empty()) {
                    env[v->name] = std::move(t);
                }
            }
        } else if (const auto* es = std::get_if<ExprStmt>(&s->node)) {
            if (const auto* inner = std::get_if<BlockExpr>(&es->expr->node)) {
                collect_block_var_types(*inner, env);
            }
        }
    }
}

std::string sanitize_incomplete_dot_line(const std::string& text, std::size_t zero_line) {
    std::string out;
    out.reserve(text.size());
    std::size_t cur_line = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t line_start = i;
        while (i < text.size() && text[i] != '\n') ++i;
        std::string_view line(text.data() + line_start, i - line_start);
        std::string_view trimmed = line;
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\r')) {
            trimmed.remove_suffix(1);
        }
        const bool incomplete_member = trimmed.ends_with(".") || trimmed.ends_with("::");
        if (cur_line == zero_line || incomplete_member) {
            // Comment out incomplete member-access lines so the enclosing function parses cleanly!
            out += "// ";
            out.append(line);
        } else {
            out.append(line);
        }
        if (i < text.size() && text[i] == '\n') {
            out.push_back('\n');
            ++i;
        }
        ++cur_line;
    }
    return out;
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

/// Extracts `receiver` when the cursor is on `member` in `receiver.member` (or `receiver?.member`).
std::string receiver_before_word(const SourceFile& src, std::size_t zero_line, std::size_t zero_col) {
    const std::string_view line = src.line_text(zero_line + 1);
    if (line.empty()) return {};
    auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    std::size_t col = std::min(zero_col, line.size() - 1);
    if (!is_word(line[col]) && col > 0 && is_word(line[col - 1])) --col;
    if (!is_word(line[col])) return {};
    std::size_t start = col;
    while (start > 0 && is_word(line[start - 1])) --start;
    if (start == 0 || line[start - 1] != '.') return {};
    std::size_t rend = start - 1;
    if (rend > 0 && line[rend - 1] == '?') --rend;
    while (rend > 0 && line[rend - 1] == ' ') --rend;
    std::size_t rstart = rend;
    while (rstart > 0 && is_word(line[rstart - 1])) --rstart;
    return std::string(line.substr(rstart, rend - rstart));
}

std::unordered_map<std::string, std::string> collect_visible_var_types(
    const AnalyzedDoc& doc,
    std::size_t zero_line
) {
    std::unordered_map<std::string, std::string> var_types;
    const std::size_t target_one_line = zero_line + 1;
    for (const auto& stmt : doc.merged_program.statements) {
        if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
            if (v->type) var_types[v->name] = type_expr_base_name(*v->type);
            else if (v->initializer) {
                if (std::string t = infer_expr_type_name(*v->initializer, var_types); !t.empty()) {
                    var_types[v->name] = std::move(t);
                }
            }
        } else if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
            const auto s_loc = doc.main_source->locate(stmt->span.start);
            const auto e_loc = doc.main_source->locate(stmt->span.end());
            if (target_one_line >= s_loc.line && target_one_line <= e_loc.line + 1) {
                for (const auto& p : f->params) {
                    if (p.type) var_types[p.name] = type_expr_base_name(*p.type);
                }
                collect_block_var_types(f->body, var_types);
            }
        } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
            const auto s_loc = doc.main_source->locate(stmt->span.start);
            const auto e_loc = doc.main_source->locate(stmt->span.end());
            if (target_one_line >= s_loc.line && target_one_line <= e_loc.line + 1) {
                var_types["self"] = td->name;
                for (const auto& m : td->methods) {
                    for (const auto& p : m.params) {
                        if (p.type) var_types[p.name] = type_expr_base_name(*p.type);
                    }
                    collect_block_var_types(m.body, var_types);
                }
            }
        }
    }
    return var_types;
}

const SymbolEntry* resolve_symbol_at(
    const AnalyzedDoc& doc,
    std::size_t line,
    std::size_t character,
    const std::string& word
) {
    const std::string recv = receiver_before_word(*doc.main_source, line, character);
    if (!recv.empty()) {
        const auto var_types = collect_visible_var_types(doc, line);
        if (auto vit = var_types.find(recv); vit != var_types.end()) {
            for (const auto& sym : doc.symbols) {
                if (sym.name == word && sym.owner_type == vit->second) return &sym;
            }
        }
        // Fallback: any member with that name
        for (const auto& sym : doc.symbols) {
            if (sym.name == word && !sym.owner_type.empty()) return &sym;
        }
    }
    // Prefer top-level symbols when not after `.`
    for (const auto& sym : doc.symbols) {
        if (sym.name == word && sym.owner_type.empty()) return &sym;
    }
    for (const auto& sym : doc.symbols) {
        if (sym.name == word) return &sym;
    }
    return nullptr;
}

std::string LspServer::build_hover_json(const std::string& uri, std::size_t line, std::size_t character) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "null";

    const AnalyzedDoc doc = analyze_document(uri, it->second);
    const std::string word = word_at_position(*doc.main_source, line, character);
    if (word.empty()) return "null";

    if (const SymbolEntry* sym = resolve_symbol_at(doc, line, character, word)) {
        const std::string md = std::format("```noxl\n{}\n```", sym->signature);
        return std::format("{{\"contents\":{{\"kind\":\"markdown\",\"value\":{}}}}}", json_escape(md));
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

    if (const SymbolEntry* sym = resolve_symbol_at(doc, line, character, word)) {
        return std::format(
            "{{\"uri\":{},\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}}}}",
            json_escape(sym->uri),
            sym->start.line > 0 ? sym->start.line - 1 : 0,
            sym->start.column > 0 ? sym->start.column - 1 : 0,
            sym->end.line > 0 ? sym->end.line - 1 : 0,
            sym->end.column > 0 ? sym->end.column - 1 : 0
        );
    }
    return "null";
}

std::string LspServer::build_completions_json(
    const std::string& uri,
    std::optional<std::size_t> line,
    std::optional<std::size_t> character
) {
    struct Item {
        std::string label;
        int kind;
        std::string detail;
    };

    auto serialize_items = [](const std::vector<Item>& list) -> std::string {
        std::string out = "[";
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (i > 0) out += ",";
            out += std::format(
                "{{\"label\":{},\"kind\":{},\"detail\":{}}}",
                json_escape(list[i].label), list[i].kind, json_escape(list[i].detail)
            );
        }
        out += "]";
        return out;
    };

    // Type-aware member (`obj.`) and enum (`Enum::`) completion when cursor position is provided
    if (line && character) {
        if (auto doc_it = documents_.find(uri); doc_it != documents_.end()) {
            SourceFile raw_src(uri, doc_it->second);
            const std::string_view line_text = raw_src.line_text(*line + 1);
            const std::size_t cursor = std::min(*character, line_text.size());

            // Walk back past any partial identifier already typed after `.` or `::`
            std::size_t scan = cursor;
            while (scan > 0 && (std::isalnum(static_cast<unsigned char>(line_text[scan - 1])) || line_text[scan - 1] == '_')) {
                --scan;
            }

            const bool is_enum_scope = (scan >= 2 && line_text[scan - 1] == ':' && line_text[scan - 2] == ':');
            const bool is_member_dot = (!is_enum_scope && scan >= 1 && line_text[scan - 1] == '.');
            if (is_enum_scope || is_member_dot) {
                std::size_t recv_end = is_enum_scope ? (scan - 2) : (scan - 1);
                if (is_member_dot && recv_end > 0 && line_text[recv_end - 1] == '?') --recv_end; // optional chaining `?.`
                while (recv_end > 0 && line_text[recv_end - 1] == ' ') --recv_end;
                std::size_t recv_start = recv_end;
                while (recv_start > 0 && (std::isalnum(static_cast<unsigned char>(line_text[recv_start - 1])) || line_text[recv_start - 1] == '_')) {
                    --recv_start;
                }
                const std::string receiver(line_text.substr(recv_start, recv_end - recv_start));
                if (!receiver.empty()) {
                    const std::string sanitized = sanitize_incomplete_dot_line(doc_it->second, *line);
                    const AnalyzedDoc doc = analyze_document(uri, sanitized, /*run_typecheck=*/false);

                    // 1. Enum::Variant completion
                    if (is_enum_scope) {
                        std::vector<Item> variants;
                        for (const auto& stmt : doc.merged_program.statements) {
                            if (const auto* en = std::get_if<EnumDeclStmt>(&stmt->node); en && en->name == receiver) {
                                for (const auto& v : en->variants) {
                                    std::string detail = en->name + "::" + v;
                                    if (auto pit = en->variant_payloads.find(v); pit != en->variant_payloads.end() && !pit->second.empty()) {
                                        detail += "(";
                                        for (std::size_t pi = 0; pi < pit->second.size(); ++pi) {
                                            if (pi > 0) detail += ", ";
                                            detail += pit->second[pi].name;
                                        }
                                        detail += ")";
                                    }
                                    variants.push_back({v, 20, std::move(detail)});
                                }
                            }
                        }
                        if (!variants.empty()) return serialize_items(variants);
                    }

                    // 2. Collect visible variable types (globals, params, locals, `self` inside enclosing type)
                    std::unordered_map<std::string, std::string> var_types;
                    const std::size_t target_one_line = *line + 1;
                    for (const auto& stmt : doc.merged_program.statements) {
                        if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
                            if (v->type) var_types[v->name] = type_expr_base_name(*v->type);
                            else if (v->initializer) {
                                if (std::string t = infer_expr_type_name(*v->initializer, var_types); !t.empty()) {
                                    var_types[v->name] = std::move(t);
                                }
                            }
                        } else if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
                            const auto s_loc = doc.main_source->locate(stmt->span.start);
                            const auto e_loc = doc.main_source->locate(stmt->span.end());
                            if (target_one_line >= s_loc.line && target_one_line <= e_loc.line + 1) {
                                for (const auto& p : f->params) {
                                    if (p.type) var_types[p.name] = type_expr_base_name(*p.type);
                                }
                                collect_block_var_types(f->body, var_types);
                            }
                        } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                            const auto s_loc = doc.main_source->locate(stmt->span.start);
                            const auto e_loc = doc.main_source->locate(stmt->span.end());
                            if (target_one_line >= s_loc.line && target_one_line <= e_loc.line + 1) {
                                var_types["self"] = td->name;
                                for (const auto& m : td->methods) {
                                    for (const auto& p : m.params) {
                                        if (p.type) var_types[p.name] = type_expr_base_name(*p.type);
                                    }
                                    collect_block_var_types(m.body, var_types);
                                }
                            }
                        }
                    }

                    std::string recv_type;
                    if (auto vit = var_types.find(receiver); vit != var_types.end()) {
                        recv_type = vit->second;
                    }

                    if (!recv_type.empty()) {
                        std::vector<Item> members;
                        if (recv_type == "string") {
                            members = {
                                {"len", 2, "func len() -> int"},
                                {"is_empty", 2, "func is_empty() -> bool"},
                                {"contains", 2, "func contains(sub: string) -> bool"},
                                {"starts_with", 2, "func starts_with(pre: string) -> bool"},
                                {"ends_with", 2, "func ends_with(suf: string) -> bool"},
                                {"trim", 2, "func trim() -> string"},
                                {"to_upper", 2, "func to_upper() -> string"},
                                {"to_lower", 2, "func to_lower() -> string"},
                                {"replace", 2, "func replace(from: string, to: string) -> string"},
                                {"split", 2, "func split(sep: string) -> [string]"},
                            };
                        } else if (recv_type == "List") {
                            members = {
                                {"len", 2, "func len() -> int"},
                                {"is_empty", 2, "func is_empty() -> bool"},
                                {"push", 2, "func push(val: T) -> void"},
                                {"pop", 2, "func pop() -> T"},
                                {"remove_at", 2, "func remove_at(index: int) -> T"},
                                {"contains", 2, "func contains(val: T) -> bool"},
                                {"clear", 2, "func clear() -> void"},
                            };
                        } else if (recv_type == "Map") {
                            members = {
                                {"len", 2, "func len() -> int"},
                                {"is_empty", 2, "func is_empty() -> bool"},
                                {"get", 2, "func get(key: K) <decides> -> V"},
                                {"has", 2, "func has(key: K) -> bool"},
                                {"remove", 2, "func remove(key: K) -> bool"},
                                {"clear", 2, "func clear() -> void"},
                                {"keys", 2, "func keys() -> [K]"},
                                {"values", 2, "func values() -> [V]"},
                            };
                        } else if (recv_type == "Weak") {
                            members = {
                                {"is_alive", 2, "func is_alive() -> bool"},
                                {"get", 2, "func get() -> T?"},
                            };
                        } else {
                            // User-defined struct / class / component / interface
                            for (const auto& stmt : doc.merged_program.statements) {
                                if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node); td && td->name == recv_type) {
                                    for (const auto& f : td->fields) {
                                        members.push_back({f.name, 5, std::format("{} {}: {}", f.is_mutable ? "var" : "let", f.name, f.type.name)});
                                    }
                                    for (const auto& m : td->methods) {
                                        if (m.name.starts_with("__op_")) continue;
                                        members.push_back({m.name, 2, format_func_sig(m)});
                                    }
                                    for (const auto& sig : td->signals) {
                                        members.push_back({sig.name, 23, std::format("signal {}", sig.name)});
                                    }
                                } else if (const auto* iface = std::get_if<InterfaceDeclStmt>(&stmt->node); iface && iface->name == recv_type) {
                                    for (const auto& m : iface->methods) {
                                        std::string msig = "func " + m.name + "(...)";
                                        if (m.return_type) msig += " -> " + m.return_type->name;
                                        members.push_back({m.name, 2, std::move(msig)});
                                    }
                                }
                            }
                        }
                        if (!members.empty()) return serialize_items(members);
                    }
                }
            }
        }
    }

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

std::string LspServer::build_references_json(const std::string& uri, std::size_t line, std::size_t character) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "[]";

    const AnalyzedDoc doc = analyze_document(uri, it->second, /*run_typecheck=*/false);
    const std::string target = word_at_position(*doc.main_source, line, character);
    if (target.empty()) return "[]";

    // Collect deduplicated (uri, text) across active doc, imported files, and any other open documents
    std::vector<std::pair<std::string, std::string>> files;
    std::unordered_set<std::string> seen_uris;
    files.emplace_back(uri, it->second);
    seen_uris.insert(uri);
    for (const auto& [imp_uri, imp_text] : doc.imported_files) {
        if (seen_uris.insert(imp_uri).second) {
            files.emplace_back(imp_uri, imp_text);
        }
    }
    for (const auto& [open_uri, open_text] : documents_) {
        if (seen_uris.insert(open_uri).second) {
            files.emplace_back(open_uri, open_text);
        }
    }

    std::string out = "[";
    bool first = true;
    for (const auto& [furi, ftext] : files) {
        SourceFile src(furi, ftext);
        DiagnosticEngine d;
        Lexer lex(src, d);
        for (const auto& tok : lex.tokenize()) {
            if (tok.kind == TokenKind::Identifier && tok.lexeme == target) {
                if (!first) out += ",";
                first = false;
                const auto s = src.locate(tok.span.start);
                const auto e = src.locate(tok.span.end());
                out += std::format(
                    "{{\"uri\":{},\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}}}}",
                    json_escape(furi),
                    s.line > 0 ? s.line - 1 : 0,
                    s.column > 0 ? s.column - 1 : 0,
                    e.line > 0 ? e.line - 1 : 0,
                    e.column > 0 ? e.column - 1 : 0
                );
            }
        }
    }
    out += "]";
    return out;
}

std::string LspServer::build_rename_json(
    const std::string& uri,
    std::size_t line,
    std::size_t character,
    const std::string& new_name
) {
    auto it = documents_.find(uri);
    if (it == documents_.end() || new_name.empty()) return "null";

    const AnalyzedDoc doc = analyze_document(uri, it->second, /*run_typecheck=*/false);
    const std::string target = word_at_position(*doc.main_source, line, character);
    if (target.empty()) return "null";

    std::vector<std::pair<std::string, std::string>> files;
    std::unordered_set<std::string> seen_uris;
    files.emplace_back(uri, it->second);
    seen_uris.insert(uri);
    for (const auto& [imp_uri, imp_text] : doc.imported_files) {
        if (seen_uris.insert(imp_uri).second) {
            files.emplace_back(imp_uri, imp_text);
        }
    }
    for (const auto& [open_uri, open_text] : documents_) {
        if (seen_uris.insert(open_uri).second) {
            files.emplace_back(open_uri, open_text);
        }
    }

    std::string changes = "{";
    bool first_file = true;
    for (const auto& [furi, ftext] : files) {
        SourceFile src(furi, ftext);
        DiagnosticEngine diag;
        Lexer lexer(src, diag);
        std::string edits = "[";
        bool first_edit = true;
        for (const auto& tok : lexer.tokenize()) {
            if (tok.kind == TokenKind::Identifier && tok.lexeme == target) {
                if (!first_edit) edits += ",";
                first_edit = false;
                const auto s = src.locate(tok.span.start);
                const auto e = src.locate(tok.span.end());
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
        if (!first_edit) {
            if (!first_file) changes += ",";
            first_file = false;
            changes += std::format("{}:{}", json_escape(furi), edits);
        }
    }
    changes += "}";
    if (first_file) return "null";
    return std::format("{{\"changes\":{}}}", changes);
}

std::string LspServer::build_inlay_hints_json(const std::string& uri) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "[]";

    const AnalyzedDoc doc = analyze_document(uri, it->second, /*run_typecheck=*/false);
    const SourceFile& src = *doc.main_source;

    // Build lookup tables for parameter names & return types (user funcs, methods, builtins)
    std::unordered_map<std::string, std::vector<std::string>> fn_params;
    std::unordered_map<std::string, std::string> fn_returns;
    for (const auto& b : builtin_signatures()) {
        std::vector<std::string> pnames;
        for (std::string_view p : b.params) {
            const std::size_t colon = p.find(':');
            std::string_view n = (colon == std::string_view::npos) ? p : p.substr(0, colon);
            if (!n.empty() && n != "args...") pnames.emplace_back(n);
        }
        fn_params[std::string(b.name)] = std::move(pnames);
        const std::size_t arrow = b.signature.find("-> ");
        if (arrow != std::string_view::npos) {
            fn_returns[std::string(b.name)] = std::string(b.signature.substr(arrow + 3));
        }
    }
    for (const auto& stmt : doc.merged_program.statements) {
        if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
            std::vector<std::string> pnames;
            for (const auto& p : f->params) pnames.push_back(p.name);
            fn_params[f->name] = std::move(pnames);
            if (f->return_type) fn_returns[f->name] = type_expr_base_name(*f->return_type);
        } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
            std::vector<std::string> fnames;
            for (const auto& fld : td->fields) fnames.push_back(fld.name);
            fn_params[td->name] = std::move(fnames);
            fn_returns[td->name] = td->name;
            for (const auto& m : td->methods) {
                std::vector<std::string> mp;
                for (const auto& p : m.params) mp.push_back(p.name);
                fn_params[td->name + "." + m.name] = std::move(mp);
                if (m.return_type) fn_returns[td->name + "." + m.name] = type_expr_base_name(*m.return_type);
            }
        }
    }

    struct Hint {
        std::size_t line = 0; // 0-based
        std::size_t col = 0;  // 0-based
        std::string label;
        int kind = 1;         // 1 = Type, 2 = Parameter
    };
    std::vector<Hint> hints;

    auto infer_rich_type = [&](const Expr& e, const std::unordered_map<std::string, std::string>& env) -> std::string {
        if (const auto* call = std::get_if<CallExpr>(&e.node)) {
            if (const auto* id = std::get_if<IdentifierExpr>(&call->callee->node)) {
                if (auto rit = fn_returns.find(id->name); rit != fn_returns.end()) return rit->second;
            } else if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
                const std::string rt = infer_expr_type_name(*mem->object, env);
                if (!rt.empty()) {
                    if (auto rit = fn_returns.find(rt + "." + mem->member); rit != fn_returns.end()) return rit->second;
                }
            }
        }
        return infer_expr_type_name(e, env);
    };

    auto visit_expr = [&](auto&& self, const Expr& e, const std::unordered_map<std::string, std::string>& env) -> void {
        if (const auto* call = std::get_if<CallExpr>(&e.node)) {
            const std::vector<std::string>* pnames = nullptr;
            if (const auto* id = std::get_if<IdentifierExpr>(&call->callee->node)) {
                if (auto pit = fn_params.find(id->name); pit != fn_params.end()) pnames = &pit->second;
            } else if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node)) {
                const std::string rt = infer_expr_type_name(*mem->object, env);
                if (!rt.empty()) {
                    if (auto pit = fn_params.find(rt + "." + mem->member); pit != fn_params.end()) pnames = &pit->second;
                }
            }
            if (pnames && call->args.size() >= 2) {
                for (std::size_t i = 0; i < call->args.size() && i < pnames->size(); ++i) {
                    const Expr& arg = *call->args[i];
                    if (const auto* aid = std::get_if<IdentifierExpr>(&arg.node); aid && aid->name == (*pnames)[i]) {
                        continue; // Don't clutter `foo(x: x)` when argument already matches parameter name!
                    }
                    if (arg.span.length > 0 && arg.span.start < src.content().size()) {
                        const auto loc = src.locate(arg.span.start);
                        hints.push_back(Hint{
                            loc.line > 0 ? loc.line - 1 : 0,
                            loc.column > 0 ? loc.column - 1 : 0,
                            (*pnames)[i] + ": ",
                            2
                        });
                    }
                }
            }
            for (const auto& arg : call->args) self(self, *arg, env);
        } else if (const auto* bin = std::get_if<BinaryExpr>(&e.node)) {
            self(self, *bin->left, env);
            self(self, *bin->right, env);
        } else if (const auto* blk = std::get_if<BlockExpr>(&e.node)) {
            for (const auto& s : blk->statements) {
                if (const auto* es = std::get_if<ExprStmt>(&s->node)) self(self, *es->expr, env);
            }
            if (blk->tail_expr) self(self, *blk->tail_expr, env);
        } else if (const auto* ife = std::get_if<IfExpr>(&e.node)) {
            self(self, *ife->condition, env);
            for (const auto& s : ife->then_branch.statements) {
                if (const auto* es = std::get_if<ExprStmt>(&s->node)) self(self, *es->expr, env);
            }
            if (ife->then_branch.tail_expr) self(self, *ife->then_branch.tail_expr, env);
        }
    };

    auto visit_block = [&](auto&& self_blk, const BlockExpr& blk, std::unordered_map<std::string, std::string> env) -> void {
        for (const auto& s : blk.statements) {
            if (const auto* v = std::get_if<VarDeclStmt>(&s->node)) {
                if (v->initializer) visit_expr(visit_expr, *v->initializer, env);
                if (v->type) {
                    env[v->name] = type_expr_base_name(*v->type);
                } else if (v->initializer) {
                    const std::string inferred = infer_rich_type(*v->initializer, env);
                    if (!inferred.empty() && inferred != "void") {
                        env[v->name] = inferred;
                        // Locate exact end of `v->name` on the declaration line
                        if (s->span.start < src.content().size()) {
                            const auto loc = src.locate(s->span.start);
                            const std::string_view ltxt = src.line_text(loc.line);
                            const std::size_t name_pos = ltxt.find(v->name, loc.column > 0 ? loc.column - 1 : 0);
                            if (name_pos != std::string_view::npos) {
                                hints.push_back(Hint{
                                    loc.line > 0 ? loc.line - 1 : 0,
                                    name_pos + v->name.size(),
                                    ": " + inferred,
                                    1
                                });
                            }
                        }
                    }
                }
            } else if (const auto* es = std::get_if<ExprStmt>(&s->node)) {
                visit_expr(visit_expr, *es->expr, env);
            } else if (const auto* ret = std::get_if<ReturnStmt>(&s->node)) {
                if (ret->value) visit_expr(visit_expr, *ret->value, env);
            } else if (const auto* wh = std::get_if<WhileStmt>(&s->node)) {
                visit_expr(visit_expr, *wh->condition, env);
                self_blk(self_blk, wh->body, env);
            } else if (const auto* fs = std::get_if<ForStmt>(&s->node)) {
                visit_expr(visit_expr, *fs->iterable, env);
                auto inner = env;
                inner[fs->var_name] = "int";
                self_blk(self_blk, fs->body, std::move(inner));
            }
        }
        if (blk.tail_expr) visit_expr(visit_expr, *blk.tail_expr, env);
    };

    // Parse only the main document's statements so we only emit hints inside `uri` (not imported files)
    DiagnosticEngine main_diag;
    Lexer main_lex(src, main_diag);
    Parser main_parser(src, main_lex.tokenize(), main_diag);
    const Program main_prog = main_parser.parse_program();

    std::unordered_map<std::string, std::string> global_env;
    for (const auto& stmt : main_prog.statements) {
        if (const auto* v = std::get_if<VarDeclStmt>(&stmt->node)) {
            if (v->type) global_env[v->name] = type_expr_base_name(*v->type);
            else if (v->initializer) {
                const std::string t = infer_rich_type(*v->initializer, global_env);
                if (!t.empty()) global_env[v->name] = t;
            }
        } else if (const auto* f = std::get_if<FuncDeclStmt>(&stmt->node)) {
            auto env = global_env;
            for (const auto& p : f->params) {
                if (p.type) env[p.name] = type_expr_base_name(*p.type);
            }
            visit_block(visit_block, f->body, std::move(env));
        } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
            for (const auto& m : td->methods) {
                auto env = global_env;
                env["self"] = td->name;
                for (const auto& p : m.params) {
                    if (p.type) env[p.name] = type_expr_base_name(*p.type);
                }
                visit_block(visit_block, m.body, std::move(env));
            }
        }
    }

    std::string out = "[";
    for (std::size_t i = 0; i < hints.size(); ++i) {
        if (i > 0) out += ",";
        out += std::format(
            "{{\"position\":{{\"line\":{},\"character\":{}}},\"label\":{},\"kind\":{},\"paddingLeft\":false,\"paddingRight\":false}}",
            hints[i].line, hints[i].col, json_escape(hints[i].label), hints[i].kind
        );
    }
    out += "]";
    return out;
}

std::string LspServer::build_code_actions_json(
    const std::string& uri,
    std::size_t start_line,
    std::size_t end_line
) {
    auto it = documents_.find(uri);
    if (it == documents_.end()) return "[]";

    const AnalyzedDoc doc = analyze_document(uri, it->second, /*run_typecheck=*/true);
    const SourceFile& src = *doc.main_source;

    std::string actions = "[";
    bool first = true;
    auto add_action = [&](std::string_view title, std::size_t s_line, std::size_t s_col, std::size_t e_line, std::size_t e_col, std::string_view new_text) {
        if (!first) actions += ",";
        first = false;
        actions += std::format(
            "{{\"title\":{},\"kind\":\"quickfix\",\"edit\":{{\"changes\":{{{}:["
            "{{\"range\":{{\"start\":{{\"line\":{},\"character\":{}}},\"end\":{{\"line\":{},\"character\":{}}}}},\"newText\":{}}}"
            "]}}}}}}",
            json_escape(title), json_escape(uri), s_line, s_col, e_line, e_col, json_escape(new_text)
        );
    };

    auto find_enclosing_func_line = [&](std::size_t one_based_line) -> std::optional<std::size_t> {
        for (std::size_t ln = one_based_line; ln >= 1; --ln) {
            const std::string_view txt = src.line_text(ln);
            if (txt.find("func ") != std::string_view::npos) {
                return ln;
            }
        }
        return std::nullopt;
    };

    auto insert_effect_on_func = [&](std::size_t one_based_line, std::string_view effect_tag) {
        const std::string_view txt = src.line_text(one_based_line);
        if (txt.find(effect_tag) != std::string_view::npos) return;
        std::size_t ins_col = txt.find("->");
        if (ins_col == std::string_view::npos) ins_col = txt.find('{');
        if (ins_col == std::string_view::npos) {
            ins_col = txt.size();
            while (ins_col > 0 && (txt[ins_col - 1] == ' ' || txt[ins_col - 1] == '\r')) --ins_col;
        } else {
            while (ins_col > 0 && txt[ins_col - 1] == ' ') --ins_col;
        }
        add_action(
            std::format("Add {} effect to enclosing function", effect_tag),
            one_based_line - 1, ins_col, one_based_line - 1, ins_col,
            std::format(" {}", effect_tag)
        );
    };

    for (const auto& d : doc.diag.diagnostics()) {
        const auto d_start = src.locate(d.span.start);
        const auto d_end = src.locate(d.span.end());
        const std::size_t dl0 = d_start.line > 0 ? d_start.line - 1 : 0;
        const std::size_t dl1 = d_end.line > 0 ? d_end.line - 1 : 0;
        if (dl1 < start_line || dl0 > end_line) continue;

        // Quick Fix 1: `var` never mutated -> change `var` to `let`
        if (d.message.find("declared `var` but never mutated") != std::string::npos) {
            const std::string_view ltxt = src.line_text(d_start.line);
            if (const std::size_t vpos = ltxt.find("var "); vpos != std::string_view::npos) {
                add_action("Change 'var' to 'let'", dl0, vpos, dl0, vpos + 3, "let");
            }
        }

        // Quick Fix 2: unused variable `x` -> prefix with `_`
        if (d.message.starts_with("unused variable `")) {
            const std::size_t q1 = d.message.find('`');
            const std::size_t q2 = d.message.find('`', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) {
                const std::string vname = d.message.substr(q1 + 1, q2 - q1 - 1);
                const std::string_view ltxt = src.line_text(d_start.line);
                if (const std::size_t pos = ltxt.find(vname, d_start.column > 0 ? d_start.column - 1 : 0);
                    pos != std::string_view::npos) {
                    add_action(
                        std::format("Prefix unused variable '{}' with '_'", vname),
                        dl0, pos, dl0, pos, "_"
                    );
                }
            }
        }

        // Quick Fix 3: missing `<decides>` on enclosing function
        if (d.hint.find("<decides>") != std::string::npos || d.message.find("`<decides>`") != std::string::npos) {
            if (auto fln = find_enclosing_func_line(d_start.line)) {
                insert_effect_on_func(*fln, "<decides>");
            }
        }

        // Quick Fix 4: missing `<suspends>` on enclosing function
        if (d.hint.find("<suspends>") != std::string::npos || d.message.find("`<suspends>`") != std::string::npos) {
            if (auto fln = find_enclosing_func_line(d_start.line)) {
                insert_effect_on_func(*fln, "<suspends>");
            }
        }

        // Quick Fix 5: non-exhaustive `match` missing variant `Enum::Variant`
        if (const std::size_t mp = d.message.find("missing variant `"); mp != std::string::npos) {
            const std::size_t q1 = mp + 17;
            const std::size_t q2 = d.message.find('`', q1);
            if (q2 != std::string::npos) {
                const std::string variant = d.message.substr(q1, q2 - q1);
                const std::string_view end_txt = src.line_text(d_end.line);
                const std::size_t brace_col = end_txt.rfind('}');
                if (brace_col != std::string_view::npos) {
                    std::string indent;
                    for (char c : end_txt) {
                        if (c == ' ' || c == '\t') indent.push_back(c);
                        else break;
                    }
                    add_action(
                        std::format("Add missing match arm '{}'", variant),
                        dl1, brace_col, dl1, brace_col,
                        std::format("    {} => 0,\n{}", variant, indent)
                    );
                }
            }
        }
    }

    actions += "]";
    return actions;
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
            "\"referencesProvider\":true,"
            "\"documentSymbolProvider\":true,"
            "\"documentFormattingProvider\":true,"
            "\"inlayHintProvider\":true,"
            "\"codeActionProvider\":true,"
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

    if (*method == "textDocument/references" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line").value_or(0);
        const auto ch = extract_json_uint(json, "character").value_or(0);
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_references_json(uri, line, ch)));
        return;
    }

    if (*method == "textDocument/completion" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        const auto line = extract_json_uint(json, "line");
        const auto ch = extract_json_uint(json, "character");
        // Optional live buffer snapshot sent by VS Code so completions see current keystrokes before debounced diagnostics fire
        if (auto live_text = extract_json_string(json, "text")) {
            documents_[uri] = std::move(*live_text);
        }
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_completions_json(uri, line, ch)));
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

    if (*method == "textDocument/inlayHint" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_inlay_hints_json(uri)));
        return;
    }

    if (*method == "textDocument/codeAction" && id) {
        const auto uri = extract_json_string(json, "uri").value_or("");
        // Extract start/end line from `"range":{"start":{"line":...},"end":{"line":...}}`
        std::size_t s_line = 0;
        std::size_t e_line = 0;
        if (const std::size_t rpos = json.find("\"range\""); rpos != std::string::npos) {
            if (const std::size_t spos = json.find("\"start\"", rpos); spos != std::string::npos) {
                s_line = extract_json_uint(json.substr(spos), "line").value_or(0);
            }
            if (const std::size_t epos = json.find("\"end\"", rpos); epos != std::string::npos) {
                e_line = extract_json_uint(json.substr(epos), "line").value_or(s_line);
            } else {
                e_line = s_line;
            }
        }
        send_message(std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":{}}}", *id, build_code_actions_json(uri, s_line, e_line)));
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
