#pragma once

#include "nox/ast.hpp"
#include "nox/source.hpp"

namespace nox {

/// Monomorphizes all instantiated generic types (`struct Box<T>`, `class Pool<T>`)
/// and generic functions (`func identity<T>(x: T) -> T`) in `program` into concrete specializations.
void monomorphize_program(Program& program, DiagnosticEngine& diagnostics);

/// Canonical mangled name for a generic instantiation (e.g. `Pair<int, string>` -> `Pair__int__string`).
[[nodiscard]] std::string mangle_generic_name(const std::string& base, const std::vector<TypeExpr>& args);

} // namespace nox
