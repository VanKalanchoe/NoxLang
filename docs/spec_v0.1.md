# NoxLang Specification — v0.1 (Draft)

**NoxLang** is a statically-typed, memory-safe programming and game scripting language designed to power gameplay and high-performance game logic inside the **Noxiouse** C++ game engine (and standalone via the `noxlang` CLI).

- **File Extension:** `.noxl` (avoids clashing with Noxiouse `.nox` scene files)
- **CLI Tool:** `noxlang`
- **Embeddable C++23 Library:** `libnox`
- **Primary Influences:**
  - **Verse:** strict safety, no raw `null`, failable expressions (`?` / `<decides>`), structured concurrency (`<suspends>`, `race`, `sync`, `spawn`), garbage-collected heap, hot-reloadable design.
  - **GDScript:** `@export` inspector fields, first-class `signal`s, minimal boilerplate.
  - **C#:** strong static types, stack-allocated value types (`struct`) vs. heap-allocated reference types (`class`), generics, interfaces, and a future native/AOT fast backend.

---

## 1. Execution & Memory Model

1. **Two Execution Modes, One Language:**
   - **Scripting Mode (Built First):** Fast compilation to bytecode executed by `libnox`'s VM, supporting **live hot-reloading** while the game runs.
   - **Native Mode (Future):** Same typed IR compiled to native machine code for maximum speed.
2. **Memory Management (Verse + C# Style):**
   - **`struct` (Value Types):** Stack-allocated / copied by value (`Vec2`, `Vec3`, `Color`, `Transform`). Zero GC pressure in hot game loops.
   - **`class` / `component` / closures / strings (Reference Types):** Managed by a **tracing Mark-and-Sweep Garbage Collector** (no raw pointers, no manual `delete`, no reference-cycle leaks).
3. **Engine Boundary:**
   - Low-level engine systems (renderer, physics, audio, ECS) stay in native C++ inside Noxiouse.
   - Game developers write game logic in `.noxl` without needing to touch C++.

---

## 2. Lexical Structure (Implemented in Step 1)

### Comments
```noxl
// Single-line comment

/* Multi-line block comment
   /* Block comments can be nested! */
*/
```

### Identifiers & Keywords
- Identifiers start with a letter or `_`, followed by letters, digits, or `_`.
- Reserved keywords:
  - Declarations: `let`, `var`, `func`, `struct`, `class`, `component`, `enum`, `interface`, `signal`, `module`, `import`
  - Control flow: `if`, `else`, `match`, `loop`, `while`, `for`, `in`, `break`, `continue`, `return`
  - Concurrency (Verse-inspired): `race`, `sync`, `spawn`, `await`
  - Values & Types: `true`, `false`, `self`, `as`, `is`
  - Modifiers: `pub`, `mut`

### Literals
- **Integers:** `42`, `1_000_000`, `0xFF`, `0b1010`
- **Floats:** `3.14`, `0.5`, `1_000.25`, `1e-3`
- **Strings:** `"Hello, NoxLang!\n"` (supports `\n`, `\r`, `\t`, `\"`, `\\`)
- **Booleans:** `true`, `false`

### Attributes & Specifiers
- **GDScript-style Attributes:** `@export`, `@onready`, `@native`
- **Verse-style Effect Specifiers (Phase 2–3):** `<decides>`, `<suspends>`, `<transacts>`

---

## 3. Core Language Syntax (Curly-Brace v0.1)

### Variables (Immutable by Default)
```noxl
let max_speed: float = 8.0      // Immutable binding
var health: float = 100.0       // Mutable variable
let count = 10                  // Local type inference (int)
```

### Functions & Effect Specifiers
```noxl
func add(a: int, b: int) -> int {
    return a + b
}

// Expression-style implicit return (last expression in block)
func square(x: float) -> float {
    x * x
}

// Verse-inspired failable function (<decides>) — no raw null!
func find_enemy(name: string) <decides> -> Enemy {
    let enemy = World.lookup(name)?
    enemy.is_alive
    enemy
}

// Verse-inspired coroutine (<suspends>) — pauses across frames
func patrol(speed: float) <suspends> {
    race {
        walk_path(speed)
        await on_damaged
    }
}
```

### Value Types (`struct`) vs. Reference Types (`class` / `component`)
```noxl
struct Vec3 {
    x: float
    y: float
    z: float
}

component GuardAI {
    @export var move_speed: float = 4.5
    @export var alert_radius: float = 12.0

    signal on_spotted(target: Entity)
    signal on_damaged(amount: float)

    var health: float = 100.0
}
```

---

## 4. Implementation Milestones

| Phase | Goal | Status |
| :--- | :--- | :--- |
| **Step 1** | C++23 CMake scaffold, SourceMap & Diagnostics, Full Lexer, `noxlang` CLI, Unit Tests | **Done** |
| **Step 2** | Recursive-Descent + Pratt Parser, AST, Tree-Walk Evaluator (`noxlang run` & live REPL) | **Done** |
| **Step 3** | Catch2 v3, Static Type Checker (`noxlang check`), `struct` vs `class`/`component`, Verse `<decides>` / `?` / `if let` | **Done** |
| **Step 4** | Bytecode Compiler, Stack VM, Tracing Mark-and-Sweep GC, Hot-Reloading, Sandbox Budget | **Done** |
| **Step 5** | Engine-agnostic C++ Host Bridge (`HostRegistry`), `@export` Reflection, `signal`s, Verse `<suspends>` / `race` / `sync` / `spawn` / `await` / `sleep` Fiber Scheduler | **Done** |
| **Step 6** | Core Completeness (`[T]`/`List<T>`, `for..in`, `enum`/`match`, `import`), Fast Native C++23 Backend (`noxlang build`), Built-in LSP (`noxlang lsp`) & VS Code Extension | **Done** |
