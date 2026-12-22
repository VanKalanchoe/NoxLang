#include <chrono>
#include <iomanip>
#include <iostream>
#include <sstream>
#include "nox/compiler.hpp"
#include "nox/lexer.hpp"
#include "nox/parser.hpp"
#include "nox/sema.hpp"
#include "nox/vm.hpp"

int main() {
    const std::string src_v1 = R"NOX(
component Enemy {
    var hp: float = 100.0
    var armor: float = 0.25
    func tick(dmg: float) {
        self.hp = clamp(self.hp - dmg * (1.0 - self.armor), 0.0, 100.0)
    }
}
var world: [Enemy] = []
func init_world() {
    var i: int = 0
    while i < 2000 {
        world.push(Enemy(100.0, 0.25))
        i = i + 1
    }
}
)NOX";

    const std::string src_v2 = R"NOX(
component Enemy {
    var hp: float = 100.0
    var armor: float = 0.25
    var shield: float = 25.0
    func tick(dmg: float) {
        self.hp = clamp(self.hp - dmg * (1.0 - self.armor), 0.0, 100.0)
    }
}
var world: [Enemy] = []
func init_world() {
    var i: int = 0
    while i < 2000 {
        world.push(Enemy(100.0, 0.25, 25.0))
        i = i + 1
    }
}
)NOX";

    auto compile_src = [](const std::string& code) -> nox::CompiledModule {
        nox::SourceFile sf("enemy.noxl", code);
        nox::DiagnosticEngine diag;
        nox::Lexer lex(sf, diag);
        auto toks = lex.tokenize();
        nox::Parser parser(sf, toks, diag);
        auto prog = parser.parse_program();
        nox::TypeChecker tc;
        (void)tc.check(prog, diag);
        nox::BytecodeCompiler comp;
        auto mod = comp.compile(sf, prog, diag);
        return std::move(*mod);
    };

    std::ostringstream sink;
    nox::VM vm(sink);
    vm.load(compile_src(src_v1));
    (void)vm.run(nullptr, nullptr, false);
    (void)vm.call("init_world");

    // Warmup + best of 5 full hot-reload cycles (lex + parse + typecheck + compile + migrate 2,000 live objects!)
    double best_code_only_ms = 999999.0;
    double best_schema_migrate_ms = 999999.0;

    for (int r = 0; r < 5; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        auto mod_v1 = compile_src(src_v1);
        auto rep1 = vm.hot_reload(std::move(mod_v1));
        const auto t1 = std::chrono::steady_clock::now();
        const double dt1 = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (dt1 < best_code_only_ms) best_code_only_ms = dt1;

        const auto t2 = std::chrono::steady_clock::now();
        auto mod_v2 = compile_src(src_v2);
        auto rep2 = vm.hot_reload(std::move(mod_v2));
        const auto t3 = std::chrono::steady_clock::now();
        const double dt2 = std::chrono::duration<double, std::milli>(t3 - t2).count();
        if (dt2 < best_schema_migrate_ms) best_schema_migrate_ms = dt2;
        if (!rep1 || !rep2) return 1;
    }

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "RELOAD_CODE_MS: " << best_code_only_ms << "\n";
    std::cout << "RELOAD_MIGRATE_2000_MS: " << best_schema_migrate_ms << "\n";
    return 0;
}
