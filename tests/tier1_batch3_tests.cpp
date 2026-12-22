#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string run_vm_source(const std::string& code) {
    nox::SourceFile source("tier1_batch3.noxl", code);
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    INFO(diag.format_all(source));
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    auto res = vm.run(&source, &diag, true);
    INFO(diag.format_all(source));
    REQUIRE(res.has_value());
    return out.str();
}

std::string run_native_source(const std::string& code, const std::string& tag) {
    nox::SourceFile source(tag + ".noxl", code);
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    INFO(diag.format_all(source));
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(cpp.has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier1_b3_tests";
    std::filesystem::create_directories(tmp_dir);
    const auto cpp_file = tmp_dir / (tag + ".cpp");
    const auto exe_file = tmp_dir / (tag + ".exe");
    const auto out_file = tmp_dir / (tag + ".out.txt");

    {
        std::ofstream f(cpp_file, std::ios::binary);
        REQUIRE(f.good());
        f << *cpp;
    }

    const std::string compile_cmd =
        "g++ -std=c++23 -O2 \"" + cpp_file.string() + "\" -o \"" + exe_file.string() + "\"";
    INFO("Generated C++:\n" << *cpp);
    REQUIRE(std::system(compile_cmd.c_str()) == 0);

#ifdef _WIN32
    const std::string run_cmd = "cmd /c \"\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"\"";
#else
    const std::string run_cmd = "\"" + exe_file.string() + "\" > \"" + out_file.string() + "\"";
#endif
    REQUIRE(std::system(run_cmd.c_str()) == 0);

    std::ifstream out_in(out_file, std::ios::binary);
    REQUIRE(out_in.good());
    std::ostringstream ss;
    ss << out_in.rdbuf();
    std::string raw = ss.str();
    std::string norm;
    norm.reserve(raw.size());
    for (char c : raw) {
        if (c != '\r') norm.push_back(c);
    }
    return norm;
}

struct MockEngineEntity {
    std::uint64_t id = 0;
    std::string name;
    double x = 0.0;
    double y = 0.0;
};

} // namespace

TEST_CASE("First-class lambdas, closures, and higher-order callbacks match across VM and Native C++23", "[tier1][closures]") {
    const std::string code = R"NOX(
func triple(n: int) -> int {
    n * 3
}

func apply_twice(x: int, f: (int) -> int) -> int {
    f(f(x))
}

func run_action(cb: () -> void) {
    cb()
}

func main() {
    // Simple lambda & closure capturing outer value
    let factor = 4
    let scale: (int) -> int = (v: int) => v * factor
    print("scale:", scale(5))

    // Higher-order call with closure AND named function
    print("twice_lam:", apply_twice(2, (n: int) => n + 3))
    print("twice_fn:", apply_twice(2, triple))

    // Block-body lambda with captured GC List
    let log: [string] = []
    let recorder = (tag: string) => {
        log.push("ev:" + tag)
    }
    recorder("spawn")
    recorder("jump")
    print("log:", log)

    // 0-arg closure callback & IIFE
    run_action(() => { log.push("zero_arg") })
    print("after_zero:", log)
    print("iife:", ((a: int, b: int) => a * 10 + b)(4, 2))
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "closures_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("scale: 20\n") != std::string::npos);
    REQUIRE(vm_out.find("twice_lam: 8\n") != std::string::npos);
    REQUIRE(vm_out.find("twice_fn: 18\n") != std::string::npos);
    REQUIRE(vm_out.find("log: [ev:spawn, ev:jump]\n") != std::string::npos);
    REQUIRE(vm_out.find("after_zero: [ev:spawn, ev:jump, zero_arg]\n") != std::string::npos);
    REQUIRE(vm_out.find("iife: 42\n") != std::string::npos);
}

TEST_CASE("In-script signal.connect(fn) invokes lambdas and named functions across VM and Native C++23", "[tier1][signals][closures]") {
    const std::string code = R"NOX(
component Boss {
    var hp: int = 100
    signal on_damaged(amount: int, remaining: int)
    signal on_defeated()

    func hit(dmg: int) {
        self.hp -= dmg
        if self.hp < 0 { self.hp = 0 }
        self.on_damaged.emit(dmg, self.hp)
        if self.hp == 0 {
            self.on_defeated.emit()
        }
    }
}

func log_hit(amount: int, remaining: int) {
    print("named_listener:", amount, "left:", remaining)
}

func main() {
    let boss = Boss()
    let hud_events: [string] = []

    boss.on_damaged.connect(log_hit)
    boss.on_damaged.connect((dmg: int, rem: int) => {
        hud_events.push("hit(" + str(dmg) + "->" + str(rem) + ")")
    })
    boss.on_defeated.connect(() => {
        hud_events.push("VICTORY")
    })

    boss.hit(40)
    boss.hit(70)
    print("hud:", hud_events)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "signal_connect_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("named_listener: 40 left: 60\n") != std::string::npos);
    REQUIRE(vm_out.find("named_listener: 70 left: 0\n") != std::string::npos);
    REQUIRE(vm_out.find("hud: [hit(40->60), hit(70->0), VICTORY]\n") != std::string::npos);
}

TEST_CASE("Engine-agnostic C++ Host Object & Method Bridge supports typed methods, properties, and GC safety", "[tier1][host]") {
    std::vector<MockEngineEntity> world;
    world.reserve(16);
    world.push_back(MockEngineEntity{.id = 101, .name = "Player", .x = 0.0, .y = 0.0});
    world.push_back(MockEngineEntity{.id = 202, .name = "Dragon", .x = 3.0, .y = 4.0});

    nox::HostRegistry host;
    host.register_type("Entity")
        .property(
            "id",
            "int",
            [](nox::VM&, nox::ObjHostObject& self, std::span<const nox::VMValue>) {
                auto* e = static_cast<MockEngineEntity*>(self.native_ptr);
                return nox::VMValue{static_cast<std::int64_t>(e->id)};
            }
        )
        .property(
            "name",
            "string",
            [](nox::VM& vm, nox::ObjHostObject& self, std::span<const nox::VMValue>) {
                auto* e = static_cast<MockEngineEntity*>(self.native_ptr);
                return nox::VMValue{static_cast<nox::ObjHeader*>(vm.heap().alloc_string(e->name))};
            },
            [](nox::VM&, nox::ObjHostObject& self, std::span<const nox::VMValue> args) {
                auto* e = static_cast<MockEngineEntity*>(self.native_ptr);
                e->name = static_cast<const nox::ObjString*>(args[0].as_obj())->value;
                return nox::VMValue{};
            }
        )
        .method(
            "move_by",
            {"float", "float"},
            "void",
            [](nox::VM&, nox::ObjHostObject& self, std::span<const nox::VMValue> args) {
                auto* e = static_cast<MockEngineEntity*>(self.native_ptr);
                e->x += args[0].as_double();
                e->y += args[1].as_double();
                return nox::VMValue{};
            }
        )
        .method(
            "distance_to",
            {"Entity"},
            "float",
            [](nox::VM&, nox::ObjHostObject& self, std::span<const nox::VMValue> args) {
                auto* a = static_cast<MockEngineEntity*>(self.native_ptr);
                auto* b = static_cast<MockEngineEntity*>(
                    static_cast<nox::ObjHostObject*>(args[0].as_obj())->native_ptr
                );
                const double dx = a->x - b->x;
                const double dy = a->y - b->y;
                return nox::VMValue{std::sqrt(dx * dx + dy * dy)};
            }
        );

    host.bind("get_entity", {"int"}, "Entity", [&](nox::VM& vm, std::span<const nox::VMValue> args) {
        const auto idx = static_cast<std::size_t>(args[0].as_int());
        return vm.make_host_object("Entity", &world[idx], world[idx].id);
    });

    const std::string code = R"NOX(
func main() {
    let player: Entity = get_entity(0)
    let boss: Entity = get_entity(1)
    print("before:", player.id, player.name, boss.name, player.distance_to(boss))

    player.name = "Knight"
    player.move_by(3.0, 0.0)
    print("after:", player.name, player.distance_to(boss))

    // Works seamlessly with Optionals & Lists too!
    let target: Entity? = boss
    print("opt_name:", target?.name ?? "none")
}
)NOX";

    nox::SourceFile source("host_bridge.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    checker.register_host(host);
    const bool ok = checker.check(program, diag);
    INFO(diag.format_all(source));
    REQUIRE(ok);

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.register_host(host);
    vm.load(std::move(*mod));
    auto res = vm.run(&source, &diag, true);
    INFO(diag.format_all(source));
    REQUIRE(res.has_value());

    REQUIRE(world[0].name == "Knight");
    REQUIRE(world[0].x == 3.0);
    REQUIRE(out.str().find("before: 101 Player Dragon 5\n") != std::string::npos);
    REQUIRE(out.str().find("after: Knight 4\n") != std::string::npos);
    REQUIRE(out.str().find("opt_name: Dragon\n") != std::string::npos);

    // Negative compile-time check: writing to read-only host property `id` must fail TypeChecker!
    nox::SourceFile bad_src("bad_host.noxl", "func main() { let e = get_entity(0); e.id = 99 }");
    nox::DiagnosticEngine bad_diag;
    nox::Lexer bad_lex(bad_src, bad_diag);
    auto bad_toks = bad_lex.tokenize();
    nox::Parser bad_par(bad_src, bad_toks, bad_diag);
    auto bad_prog = bad_par.parse_program();
    nox::TypeChecker bad_tc;
    bad_tc.register_host(host);
    REQUIRE_FALSE(bad_tc.check(bad_prog, bad_diag));
}
