#pragma once

#include <expected>
#include <string>

#include "nox/ast.hpp"
#include "nox/bytecode.hpp"
#include "nox/source.hpp"

namespace nox {

/// Compiles a parsed (and type-checked) NoxLang AST into a hot-reloadable CompiledModule.
class BytecodeCompiler {
public:
    [[nodiscard]] std::expected<CompiledModule, std::string> compile(
        const SourceFile& source,
        const Program& program,
        DiagnosticEngine& diagnostics
    );
};

} // namespace nox
