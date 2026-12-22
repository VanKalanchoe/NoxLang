#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "nox/ast.hpp"
#include "nox/source.hpp"

namespace nox {

struct LoadedProgram {
    std::vector<std::unique_ptr<SourceFile>> sources; // Index 0 is entry file
    Program program;                                  // Topologically merged AST

    [[nodiscard]] const SourceFile& entry_source() const { return *sources.front(); }
};

/// Loads a `.noxl` entry file and recursively resolves relative `import "..."` modules
/// in topological order with diamond deduplication and circular-import detection.
class ModuleLoader {
public:
    [[nodiscard]] std::expected<LoadedProgram, std::string> load(
        const std::filesystem::path& entry_path,
        DiagnosticEngine& diagnostics
    );
};

} // namespace nox
