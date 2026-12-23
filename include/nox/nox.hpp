#pragma once

#include <string_view>

#include "nox/ast.hpp"
#include "nox/bytecode.hpp"
#include "nox/bytecode_io.hpp"
#include "nox/codegen.hpp"
#include "nox/compiler.hpp"
#include "nox/dap.hpp"
#include "nox/debug_session.hpp"
#include "nox/eval.hpp"
#include "nox/formatter.hpp"
#include "nox/gc.hpp"
#include "nox/host.hpp"
#include "nox/lexer.hpp"
#include "nox/lsp.hpp"
#include "nox/module_loader.hpp"
#include "nox/monomorph.hpp"
#include "nox/parser.hpp"
#include "nox/sema.hpp"
#include "nox/source.hpp"
#include "nox/token.hpp"
#include "nox/vm.hpp"

namespace nox {

inline constexpr std::string_view kVersion = "0.2.0";
inline constexpr std::string_view kFileExtension = ".noxl";

} // namespace nox
