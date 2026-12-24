# NoxLang

**NoxLang** (`.noxl`) is a statically-typed, memory-safe **programming and game scripting language** written from scratch in **C++23** (`libnox` + `noxlang` CLI).

Inspired by **Verse**, **GDScript**, and **C#**, NoxLang gives you **one language** with two execution modes:
- **Dev / Hot-Reload Bytecode VM** — compiles `.noxl` in milliseconds, supports live hot-reloading with automatic field migration, deterministic instruction budgets, incremental tri-color GC, and fiber coroutines.
- **Shipped Native C++23 (`noxlang build`)** — compiles the **exact same `.noxl` code** (including `<suspends>` coroutines, `<transacts>` rollback, and generics) to optimized native machine code (`-O3`).

`libnox` is **100% engine-agnostic** with zero third-party runtime dependencies, ready to embed into C++23 game engines (such as **Noxiouse**) or run standalone.

---

## Highlights

- **Verse Safety & Effects:** `<decides>` failable functions (`?`, `(cond)?`, `if let`), `<transacts>` automatic rollback on failure, and structured `<suspends>` concurrency (`sleep`, `race`, `sync`, `rush`, `branch`, `spawn`, `defer`, `await`).
- **Modern Type System:** Value `struct`s (with operator overloading) vs. GC-managed `class`/`component`s, `interface`s, `Weak<T>` non-owning handles, optionals (`T?`, `none`, `??`, `?.`), Rust-style tagged-union `enum`s with exhaustive `match` destructuring, and monomorphized + interface-constrained generics (`struct Pair<A, B>`, `func hit<T: Damageable>`).
- **Game Scripting Ergonomics:** First-class `signal`s (`.connect()`, `.emit()`, `await`, C++ bridge), rich `@export(min, max, step, category)` inspector metadata, `@persistable` schema validation with `to_json()` / `from_json<T>()`, default parameters, lambdas/closures, format specifiers (`{hp:.1}`, `{id:04}`, `{n:x}`), and deterministic `seed_rand(seed)`.
- **Complete Tooling & Debugging:** Allman auto-formatter (`noxlang fmt` + format-on-Enter/Save), binary `.noxc` bytecode cache (`noxlang compile-bc`), built-in **VM Profiler** (`noxlang profile` + C++ `VMProfileReport`), compiler warnings (unused vars, unmutated `var`, unreachable code), engine-agnostic C++ `nox::DebugSession` API, full **DAP** step-debugger (`noxlang dap` with zero-config `F5`, conditional & hit-count breakpoints, Logpoints, Step Over/In/Out, expandable structs/classes/lists/maps, Locals/Globals, and Watch evaluation), automatic `#line` `.noxl` mapping (`noxlang build --debug`), and a full **LSP** (`noxlang lsp` with Inlay Type/Parameter Hints, `Ctrl+.` Quick Fixes, type-aware `obj.` / `Enum::` completions, method Go-to-Definition, Find References, cross-file Rename, and Signature Help).
- **Tested:** **81/81 Catch2 v3 unit & parity tests** verifying identical behavior across the Bytecode VM and Native C++23 backend.

---

## Performance Snapshot (Windows x64)

Measured with `scripts/run_benchmarks.ps1` across 5 gameplay & compute workloads:

| Benchmark | NoxLang Native (`-O3`) | C# (.NET 10 Release) | C++23 (`-O3`) | NoxLang Hot-Reload VM | Python 3.14 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `fib(30)` (recursion) | **0.83 ms** | 2.66 ms | 1.99 ms | **90.2 ms** | 106.4 ms |
| `Vec2` 500k physics steps | **0.74 ms** | 0.90 ms | 0.45 ms | **74.4 ms** | 89.2 ms |
| `Map` 10k inventory ops | **0.18 ms** | 0.59 ms | 0.68 ms | **1.74 ms** | 1.76 ms |
| `2,000 Enemies` AI tick | **0.062 ms** | 0.14 ms | 0.13 ms | **5.68 ms** | 5.90 ms |
| `50k Objects` alloc + GC | **0.25 ms** | 0.25 ms | 0.41 ms | **4.84 ms** | 7.06 ms |

> Full methodology, interactive charts, and honest caveats are in `docs-site/index.html` -> **Benchmarks & Honest Caveats**.

---

## Documentation Website

Open `docs-site/index.html` directly in any browser (zero install, works offline via `file:///`) for the full interactive NoxLang documentation with search, syntax highlighting, Dark/Light themes, and copyable code examples.

---

## Quick Start (Fresh Clone)

### Windows
```powershell
# 1. Fetch Catch2 v3.7.1 into vendors/ (optional — CMake FetchContent also works automatically)
.\scripts\install_dependencies.bat

# 2. Configure build (default: Visual Studio + ClangCL; or pass --ninja / --msvc)
.\scripts\setup_build.bat --ninja

# 3. Build libnox, noxlang CLI, and Catch2 tests
cmake --build build

# 4. Run all 81 Catch2 tests
ctest --test-dir build --parallel 4 --output-on-failure
```

### macOS / Linux
```bash
./scripts/install_dependencies.sh
./scripts/setup_build.sh
cmake --build build --parallel
ctest --test-dir build --parallel 4 --output-on-failure
```

---

## CLI Cheat Sheet

```powershell
# Run .noxl scripts (or precompiled .noxc bytecode caches)
.\build\noxlang.exe run examples\hello.noxl
.\build\noxlang.exe run examples\v02_showcase.noxl

# Compile to a standalone native binary (C++23 -O3, or --debug with -g + #line .noxl symbols)
.\build\noxlang.exe build examples\combat_sim.noxl -o build\combat_sim.exe
.\build\noxlang.exe build examples\combat_sim.noxl --debug -o build\combat_sim_dbg.exe

# Precompile to binary .noxc bytecode cache
.\build\noxlang.exe compile-bc examples\combat_sim.noxl -o build\combat_sim.noxc

# Format .noxl files (or verify formatting in CI with --check)
.\build\noxlang.exe fmt examples\hello.noxl --check

# Benchmark Bytecode VM vs. Native C++23 & profile hot functions
.\build\noxlang.exe bench examples\bench_fib.noxl
.\build\noxlang.exe profile examples\bench_fib.noxl

# Scaffold a new project & run *_test.noxl scripts
.\build\noxlang.exe new MyGameScripts
.\build\noxlang.exe test MyGameScripts

# Type-check, inspect bytecode / generated C++23 / AST, or launch REPL
.\build\noxlang.exe check examples\modules_and_match.noxl
.\build\noxlang.exe disasm examples\combat_sim.noxl
.\build\noxlang.exe emit-cpp examples\combat_sim.noxl
.\build\noxlang.exe repl
```

---

## VS Code Extension (LSP + DAP)

Install the zero-dependency VS Code extension (syntax highlighting, live errors, hover docs, go-to-definition, signature help, rename, formatting, and step-debugging):

```powershell
.\scripts\install_vscode_extension.bat
```

Or install the packaged `.vsix` via VS Code (`Extensions -> ... -> Install from VSIX...`) after running `scripts/package_vscode_vsix.ps1`.

---

## Project Layout

- `include/nox/` — Public C++23 embedding headers (`libnox`)
- `src/lexer/`, `src/parser/`, `src/sema/` — Tokenizer, parser, formatter, module loader, monomorphizer, static type & effect checker
- `src/vm/` — Bytecode compiler, `.noxc` binary serializer, stack VM, incremental tri-color GC, fiber scheduler, hot-reload
- `src/native/` — Standalone C++23 native backend (`noxlang build`)
- `src/lsp/`, `src/dap/` — Built-in Language Server (`noxlang lsp`) and Debug Adapter (`noxlang dap`)
- `src/eval/`, `src/cli/` — Reference tree-walk interpreter (REPL) and `noxlang` CLI
- `editors/vscode/` — Zero-dependency VS Code extension
- `docs/`, `docs-site/` — Language specs (`spec_v0.1.md`, `spec_v0.2.md`) and interactive docs website
- `benchmarks/` — Cross-language benchmarks (NoxLang, C++23, C#, Python)
- `examples/`, `tests/` — Example `.noxl` scripts and 81 Catch2 v3 tests

## License

MIT — see [LICENSE](LICENSE).
