# NoxLang Documentation (v0.2)

Welcome to the **NoxLang** (`.noxl`) documentation — a statically-typed, memory-safe programming and game scripting language built in **C++23**, combining **Verse** safety and structured concurrency (`<decides>`, `<suspends>`, `race`/`sync`, failable maps, string interpolation), **GDScript** ergonomics (`@export`, `signal`s), and **C#** memory layout (`struct` vs. `class`/`component`, `interface`s, native `-O2` compilation).

## Viewing Locally (Zero Setup)

Open `docs-site/index.html` directly in any browser (works offline over `file:///` with full search, NoxLang syntax highlighting, and Dark/Light themes).

## Hosting on Read the Docs / GitHub Pages

- **GitHub Pages:** Publish the `docs-site/` folder directly as a static site (uses `index.html` + `assets/`).
- **Sphinx / Read the Docs:** Configured via `docs-site/conf.py` and `docs-site/requirements.txt`:

```bash
pip install -r docs-site/requirements.txt
sphinx-build -b html docs-site docs-site/_build/html
```

## Documentation Sections

1. **Welcome to NoxLang** — Design philosophy, Verse/GDScript/C# comparison, compiler pipeline.
2. **Getting Started & VS Code** — Fresh clone scripts, Catch2 tests, zero-npm `.vsix` extension & LSP v2.
3. **Verse Tradeoffs & v0.3 Roadmap** — Which Verse strengths to keep/deepen, which Verse pain points to avoid, and what to borrow from C#, GDScript, Rust, Kotlin/Swift, and LuaJIT.
4. **Variables, Types & Control Flow** — `let`/`var`, primitives, Verse `{expr}` string interpolation, loops.
5. **Structs, Classes, Interfaces & Enums** — Value vs. GC reference types, `@export`, `interface` contracts, exhaustive `match`.
6. **Lists, Maps & Multi-File Imports** — `[T]`, `Map<K, V>` / `[K]V` with `<decides>` `.get()`, `import "..."`.
7. **Failable Expressions (`<decides>`)** — `(cond)?` guards, `?` propagation, `if let`, zero-exception unwinding.
8. **Coroutines, `race`/`sync` & Signals** — `<suspends>`, `sleep(dt)`, `spawn`, `race`, `sync`, `signal` + `await`.
9. **Stdlib, CLI & Tooling** — Math & built-in functions, complete `noxlang` CLI.
10. **Benchmarks & Honest Caveats** — Real C++23 vs. NoxLang Native vs. NoxLang VM vs. Python 3.14 comparison charts & methodology.
11. **Embedding `libnox` in C++23** — Engine-agnostic `HostRegistry`, `vm.tick(dt)`, `@export` reflection, `vm.hot_reload()`.
12. **Architecture** — Stack bytecode VM, Tracing Mark-and-Sweep GC, C++23 native codegen, LSP v2.
