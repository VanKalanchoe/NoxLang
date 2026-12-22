#include "nox/module_loader.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "nox/lexer.hpp"
#include "nox/monomorph.hpp"
#include "nox/parser.hpp"

namespace nox {

namespace {

std::expected<std::string, std::string> read_text_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::unexpected(std::format("could not open module `{}`", path.string()));
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

std::filesystem::path resolve_import_path(const std::filesystem::path& from_file, const std::string& spec) {
    std::filesystem::path rel(spec);
    if (!rel.has_extension()) {
        rel.replace_extension(".noxl");
    }
    std::filesystem::path candidate = from_file.parent_path() / rel;
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(candidate, ec);
    return ec ? candidate : canon;
}

bool load_recursive(
    const std::filesystem::path& file_path,
    LoadedProgram& out,
    std::unordered_set<std::string>& loaded,
    std::vector<std::string>& visiting,
    DiagnosticEngine& diagnostics,
    std::string& error_out
) {
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(file_path, ec);
    const std::string key = (ec ? file_path : canonical).generic_string();

    if (loaded.contains(key)) {
        return true;
    }
    if (std::find(visiting.begin(), visiting.end(), key) != visiting.end()) {
        error_out = std::format("circular import detected involving `{}`", file_path.string());
        diagnostics.error(SourceSpan{}, error_out);
        return false;
    }

    auto text = read_text_file(file_path);
    if (!text) {
        error_out = text.error();
        diagnostics.error(SourceSpan{}, error_out);
        return false;
    }

    visiting.push_back(key);

    auto src = std::make_unique<SourceFile>(file_path.string(), std::move(*text));
    const SourceFile* src_ptr = src.get();
    out.sources.push_back(std::move(src));

    Lexer lexer(*src_ptr, diagnostics);
    const auto tokens = lexer.tokenize();
    if (diagnostics.has_errors()) {
        error_out = diagnostics.format_all(*src_ptr);
        visiting.pop_back();
        return false;
    }

    Parser parser(*src_ptr, tokens, diagnostics);
    Program parsed = parser.parse_program();
    if (diagnostics.has_errors()) {
        error_out = diagnostics.format_all(*src_ptr);
        visiting.pop_back();
        return false;
    }

    // Resolve all imports before appending this file's declarations/statements
    for (const auto& stmt : parsed.statements) {
        if (const auto* imp = std::get_if<ImportStmt>(&stmt->node)) {
            const auto dep_path = resolve_import_path(file_path, imp->module_path);
            if (!load_recursive(dep_path, out, loaded, visiting, diagnostics, error_out)) {
                visiting.pop_back();
                return false;
            }
        }
    }

    // Append all non-import statements in topological dependency order
    for (auto& stmt : parsed.statements) {
        if (!std::holds_alternative<ImportStmt>(stmt->node)) {
            out.program.statements.push_back(std::move(stmt));
        }
    }

    visiting.pop_back();
    loaded.insert(key);
    return true;
}

} // namespace

std::expected<LoadedProgram, std::string> ModuleLoader::load(
    const std::filesystem::path& entry_path,
    DiagnosticEngine& diagnostics
) {
    LoadedProgram result;
    std::unordered_set<std::string> loaded;
    std::vector<std::string> visiting;
    std::string err;

    if (!load_recursive(entry_path, result, loaded, visiting, diagnostics, err)) {
        return std::unexpected(err);
    }
    monomorphize_program(result.program, diagnostics);
    return result;
}

} // namespace nox
