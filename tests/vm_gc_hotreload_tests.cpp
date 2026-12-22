#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <fstream>
#include <sstream>
#include <string>

namespace {

nox::CompiledModule compile_ok(std::string code, std::string name = "vm_test.noxl") {
    nox::SourceFile source(std::move(name), std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());
    return std::move(*mod);
}

struct VMRunResult {
    bool ok = false;
    std::string value_str;
    std::string stdout_text;
    std::string diag_text;
};

VMRunResult run_on_vm(std::string code, bool invoke_main = true) {
    nox::SourceFile source("vm_test.noxl", std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());

    nox::Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());

    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream captured;
    nox::VM vm(captured);
    vm.load(std::move(*mod));
    auto res = vm.run(&source, &diag, invoke_main);

    VMRunResult out;
    out.ok = res.has_value();
    if (res) {
        out.value_str = res->to_string();
    }
    out.stdout_text = captured.str();
    out.diag_text = diag.format_all(source);
    return out;
}

} // namespace

TEST_CASE("Bytecode VM executes arithmetic, short-circuit logic, loops, and recursion", "[vm]") {
    auto r1 = run_on_vm("1 + 2 * 3 - 4 / 2");
    REQUIRE(r1.ok);
    REQUIRE(r1.value_str == "5");

    auto r2 = run_on_vm("false && (1 / 0 == 0)");
    REQUIRE(r2.ok);
    REQUIRE(r2.value_str == "false");

    auto r3 = run_on_vm(
        "func fib(n: int) -> int {\n"
        "    if n <= 1 { return n }\n"
        "    fib(n - 1) + fib(n - 2)\n"
        "}\n"
        "func main() {\n"
        "    var sum = 0\n"
        "    var i = 0\n"
        "    loop {\n"
        "        i += 1\n"
        "        if i == 3 { continue }\n"
        "        if i > 5 { break }\n"
        "        sum += i\n"
        "    }\n"
        "    print(sum, fib(15))\n"
        "}\n"
    );
    REQUIRE(r3.ok);
    REQUIRE(r3.stdout_text == "12 610\n");
}

TEST_CASE("Bytecode VM runs structs by value, classes by reference, and Verse <decides>", "[vm][decides]") {
    auto read_example = [](const char* rel_path) {
        std::ifstream f(std::string(NOX_SOURCE_DIR) + "/" + rel_path, std::ios::binary);
        REQUIRE(f.good());
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };

    auto hello = run_on_vm(read_example("examples/hello.noxl"));
    REQUIRE(hello.ok);
    REQUIRE(hello.stdout_text.find("Hello, Noxiouse!") != std::string::npos);

    auto fib = run_on_vm(read_example("examples/fibonacci.noxl"));
    REQUIRE(fib.ok);
    REQUIRE(fib.stdout_text.find("fib(9) = 34") != std::string::npos);

    auto combat = run_on_vm(read_example("examples/combat_sim.noxl"));
    REQUIRE(combat.ok);
    REQUIRE(combat.stdout_text.find("origin: Vec3(x: 1, y: 2, z: 3) length_sq: 14") != std::string::npos);
    REQUIRE(combat.stdout_text.find("moved:  Vec3(x: 10, y: 2, z: 3) sum: Vec3(x: 1, y: 5, z: 3)") != std::string::npos);
    REQUIRE(combat.stdout_text.find("hero after damage: Hero { name: Aria, health: 75, mana: 50, max_health: 100 }") != std::string::npos);
    REQUIRE(combat.stdout_text.find("Cast fireball! Remaining mana: 20") != std::string::npos);
    REQUIRE(combat.stdout_text.find("Not enough mana for ultimate! Current mana: 20") != std::string::npos);
    REQUIRE(combat.stdout_text.find("safe_div(10, 0) fallback: -1") != std::string::npos);
}

TEST_CASE("Tracing Mark-and-Sweep GC reclaims unreachable objects AND reference cycles", "[vm][gc]") {
    // 1. Allocate garbage strings and temporary instances inside a loop, then collect
    auto mod = compile_ok(
        "class Node {\n"
        "    var label: string = \"node\"\n"
        "    var value: int = 0\n"
        "}\n"
        "var keeper = Node(\"alive\", 42)\n"
        "func make_garbage() {\n"
        "    var i = 0\n"
        "    while i < 100 {\n"
        "        let tmp = Node(\"temp_\" + str(i), i)\n"
        "        i += 1\n"
        "    }\n"
        "}\n"
    );

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(mod));
    REQUIRE(vm.run().has_value());
    REQUIRE(vm.call("make_garbage").has_value());

    const auto before = vm.gc_stats();
    REQUIRE(before.live_objects > 10u);

    const std::size_t freed = vm.collect_garbage();
    const auto after = vm.gc_stats();
    REQUIRE(freed > 0u);
    // Only `keeper` (ObjInstance) + its `"alive"` (ObjString) remain reachable!
    REQUIRE(after.live_objects == 2u);

    // 2. Prove reference cycles (A -> B -> A) are completely collected (unlike naive ref-counting!)
    auto* a = vm.heap().alloc_instance("CycleNode", {"peer"}, {});
    auto* b = vm.heap().alloc_instance("CycleNode", {"peer"}, {});
    a->set_field_by_name("peer", nox::VMValue{static_cast<nox::ObjHeader*>(b)});
    b->set_field_by_name("peer", nox::VMValue{static_cast<nox::ObjHeader*>(a)});
    REQUIRE(vm.gc_stats().live_objects == 4u);

    // Neither `a` nor `b` is rooted on stack or globals -> tracing GC frees the cycle cleanly!
    const std::size_t cycle_freed = vm.collect_garbage();
    REQUIRE(cycle_freed == 2u);
    REQUIRE(vm.gc_stats().live_objects == 2u);

    // Keeper is still intact and readable!
    auto keeper = vm.get_global("keeper");
    REQUIRE(keeper.has_value());
    REQUIRE(keeper->to_string() == "Node { label: alive, value: 42 }");
}

TEST_CASE("VM supports live hot-reloading with preserved state and automatic field migration", "[vm][hotreload]") {
    // Version 1 of a live game script
    auto v1 = compile_ok(
        "component Hero {\n"
        "    @export var health: float = 100.0\n"
        "    var legacy_tag: int = 7\n"
        "    func apply_hit(dmg: float) -> float {\n"
        "        self.health -= dmg\n"
        "        self.health\n"
        "    }\n"
        "}\n"
        "var hero = Hero()\n"
        "func hit_hero(dmg: float) -> float {\n"
        "    hero.apply_hit(dmg)\n"
        "}\n"
    );

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(v1));
    REQUIRE(vm.run().has_value());

    // Simulate gameplay: hero takes 25 damage -> health becomes 75.0
    auto hp1 = vm.call("hit_hero", {nox::VMValue{25.0}});
    REQUIRE(hp1.has_value());
    REQUIRE(hp1->to_string() == "75");

    // Now the developer edits the script live while the game is running:
    //  - Adds a brand-new `@export var shield: float = 40.0` field
    //  - Removes `legacy_tag`
    //  - Changes `apply_hit` to deal 2x critical damage and return `health + shield`!
    auto v2 = compile_ok(
        "component Hero {\n"
        "    @export var health: float = 100.0\n"
        "    @export var shield: float = 40.0\n"
        "    func apply_hit(dmg: float) -> float {\n"
        "        self.health -= dmg * 2.0\n"
        "        self.health + self.shield\n"
        "    }\n"
        "}\n"
        "var hero = Hero()\n"
        "func hit_hero(dmg: float) -> float {\n"
        "    hero.apply_hit(dmg)\n"
        "}\n"
    );

    auto report = vm.hot_reload(std::move(v2));
    REQUIRE(report.has_value());
    REQUIRE(report->live_instances_migrated == 1u);
    REQUIRE(report->fields_added == 1u);
    REQUIRE(report->fields_removed == 1u);

    // Live hero state was preserved (health == 75, NOT reset to 100!) and gained `shield: 40`!
    auto live_hero = vm.get_global("hero");
    REQUIRE(live_hero.has_value());
    REQUIRE(live_hero->to_string() == "Hero { health: 75, shield: 40 }");

    // Calling `hit_hero(10.0)` now runs the NEW v2 bytecode: health = 75 - 20 = 55, returns 55 + 40 = 95!
    auto hp2 = vm.call("hit_hero", {nox::VMValue{10.0}});
    REQUIRE(hp2.has_value());
    REQUIRE(hp2->to_string() == "95");
    REQUIRE(vm.get_global("hero")->to_string() == "Hero { health: 55, shield: 40 }");
}

TEST_CASE("VM instruction budget sandbox stops infinite loops cleanly", "[vm][sandbox]") {
    auto mod = compile_ok("func main() { loop { let x = 1 } }");
    nox::SourceFile src("inf.noxl", "func main() { loop { let x = 1 } }");
    nox::DiagnosticEngine diag;

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(mod));
    vm.set_instruction_limit(500);

    auto res = vm.run(&src, &diag, true);
    REQUIRE_FALSE(res.has_value());
    REQUIRE(diag.format_all(src).find("instruction budget (500) exceeded") != std::string::npos);
}

TEST_CASE("Disassembler outputs readable bytecode instructions", "[vm][disasm]") {
    auto mod = compile_ok("func add(a: int, b: int) -> int { a + b }");
    const std::string dis = nox::disassemble_module(mod);
    REQUIRE(dis.find("== func add ==") != std::string::npos);
    REQUIRE(dis.find("GET_LOCAL") != std::string::npos);
    REQUIRE(dis.find("ADD") != std::string::npos);
    REQUIRE(dis.find("RETURN") != std::string::npos);
}
