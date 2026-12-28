#pragma once

#include <expected>
#include <string>

#include "nox/ast.hpp"
#include "nox/source.hpp"

namespace nox {

/// Fast Native Backend: compiles a type-checked NoxLang Program into clean,
/// standalone C++23 source code ready to compile with `-O2`/`-O3` into a native executable.
///
/// Mapping:
///  - `struct`            -> stack-allocated C++ struct (zero heap overhead)
///  - `class`/`component` -> `std::shared_ptr<T>` reference type
///  - `[T]` / `List<T>`   -> `nox_rt::List<T>` (backed by `std::vector<T>`)
///  - `enum`              -> C++ `enum class` + pretty formatter
///  - `<decides>` / `?`   -> `std::optional<T>` (zero-exception failure propagation)
///  - `if let`            -> C++ `if (auto x = ...)`
struct CppCodegenOptions {
    /// When true, emits a loadable C-ABI native DLL module (`NoxAOT_*` exports) instead of `int main()`.
    bool emit_dll_module = false;
    /// Optional C++ host API prelude (e.g. `NoxAOTHostAPI` wrappers) injected after `nox_rt`.
    std::string host_prelude;
};

class CppCodegen {
public:
    /// When `source` is provided, emits `#line <n> "<file.noxl>"` directives so native
    /// debuggers (Visual Studio, Rider, RAD Debugger, GDB, LLDB) map directly to `.noxl` lines.
    [[nodiscard]] std::expected<std::string, std::string> generate(
        const Program& program,
        DiagnosticEngine& diagnostics,
        const SourceFile* source = nullptr,
        const CppCodegenOptions& options = {}
    );
};

} // namespace nox
