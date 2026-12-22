#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_vm_source(const std::string& code) {
    nox::SourceFile source("tier1_batch2.noxl", code);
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

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_tier1_b2_tests";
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

} // namespace

TEST_CASE("Struct operator overloading (+, -, *, /, unary -, +=) matches across VM and Native C++23", "[tier1][operators]") {
    const std::string code = R"NOX(
struct Vec2 {
    x: float
    y: float

    operator +(other: Vec2) -> Vec2 {
        Vec2(self.x + other.x, self.y + other.y)
    }
    operator -(other: Vec2) -> Vec2 {
        Vec2(self.x - other.x, self.y - other.y)
    }
    operator *(scale: float) -> Vec2 {
        Vec2(self.x * scale, self.y * scale)
    }
    operator /(div: float) -> Vec2 {
        Vec2(self.x / div, self.y / div)
    }
    operator -() -> Vec2 {
        Vec2(-self.x, -self.y)
    }
}

func main() {
    let a = Vec2(3.0, 4.0)
    let b = Vec2(1.0, 2.0)
    print("add:", a + b)
    print("sub:", a - b)
    print("mul:", a * 2.5)
    print("div:", a / 2.0)
    print("neg:", -a)

    var pos = Vec2(10.0, 20.0)
    pos += b * 3.0
    pos -= Vec2(1.0, 1.0)
    pos *= 2.0
    pos /= 4.0
    print("compound:", pos)
    print("orig_a:", a)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "struct_ops_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("add: Vec2(x: 4, y: 6)\n") != std::string::npos);
    REQUIRE(vm_out.find("sub: Vec2(x: 2, y: 2)\n") != std::string::npos);
    REQUIRE(vm_out.find("mul: Vec2(x: 7.5, y: 10)\n") != std::string::npos);
    REQUIRE(vm_out.find("div: Vec2(x: 1.5, y: 2)\n") != std::string::npos);
    REQUIRE(vm_out.find("neg: Vec2(x: -3, y: -4)\n") != std::string::npos);
    REQUIRE(vm_out.find("compound: Vec2(x: 6, y: 12.5)\n") != std::string::npos);
    REQUIRE(vm_out.find("orig_a: Vec2(x: 3, y: 4)\n") != std::string::npos);
}

TEST_CASE("defer executes in LIFO order on return, break, and <decides> failure across VM and Native", "[tier1][defer]") {
    const std::string code = R"NOX(
func early_return(log: [string]) -> int {
    defer log.push("first")
    defer {
        log.push("second")
    }
    log.push("body")
    return 42
}

func failing_op(log: [string], should_fail: bool) <decides> -> int {
    defer log.push("unlock_door")
    log.push("lock_door")
    (!should_fail)?
    log.push("passed")
    10
}

func loop_break(log: [string]) {
    for i in 0..5 {
        defer log.push("iter_" + str(i))
        if i == 1 {
            break
        }
    }
}

func main() {
    let log: [string] = []
    let r = early_return(log)
    print("ret:", r, log)

    log.clear()
    let v1 = failing_op(log, true) ?? -1
    print("fail:", v1, log)

    log.clear()
    let v2 = failing_op(log, false) ?? -1
    print("ok:", v2, log)

    log.clear()
    loop_break(log)
    print("loop:", log)
}
)NOX";

    const std::string vm_out = run_vm_source(code);
    const std::string native_out = run_native_source(code, "defer_test");

    REQUIRE(vm_out == native_out);
    REQUIRE(vm_out.find("ret: 42 [body, second, first]\n") != std::string::npos);
    REQUIRE(vm_out.find("fail: -1 [lock_door, unlock_door]\n") != std::string::npos);
    REQUIRE(vm_out.find("ok: 10 [lock_door, passed, unlock_door]\n") != std::string::npos);
    REQUIRE(vm_out.find("loop: [iter_0, iter_1]\n") != std::string::npos);
}

TEST_CASE("defer runs automatically when Verse race cancels a losing <suspends> branch", "[tier1][defer][concurrency]") {
    const std::string code = R"NOX(
let events: [string] = []

func long_charge() <suspends> {
    events.push("vfx_start")
    defer events.push("vfx_cleanup")
    sleep(5.0)
    events.push("vfx_never_reached")
}

func quick_interrupt() <suspends> {
    sleep(1.0)
    events.push("interrupted")
}

func run_test() <suspends> {
    race {
        long_charge()
        quick_interrupt()
    }
    events.push("after_race")
}
)NOX";

    nox::SourceFile source("defer_race.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    INFO(diag.format_all(source));
    REQUIRE(checker.check(program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&source, &diag, false).has_value());
    REQUIRE(vm.call("run_test", {}, &source, &diag).has_value());
    REQUIRE(vm.active_fiber_count() > 0);

    auto active = vm.tick(1.5, &source, &diag);
    REQUIRE(active.has_value());
    REQUIRE(*active == 0);

    auto ev = vm.get_global("events");
    REQUIRE(ev.has_value());
    REQUIRE(ev->to_string() == "[vfx_start, interrupted, vfx_cleanup, after_race]");
}

TEST_CASE("Rich @export(...) inspector metadata is reflected into C++ ExportedFieldInfo", "[tier1][export]") {
    const std::string code = R"NOX(
component PlayerStats {
    @export(min=0, max=100, step=0.5, category="Combat", tooltip="Current hit points")
    var health: float = 85.0

    @export(min=-10, max=10, category="Movement")
    var gravity_bias: int = -2

    @export
    var name: string = "Aria"

    var internal_tick: int = 0
}

let stats = PlayerStats()
)NOX";

    nox::SourceFile source("export_meta.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    INFO(diag.format_all(source));
    REQUIRE(checker.check(program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&source, &diag, false).has_value());

    auto stats_val = vm.get_global("stats");
    REQUIRE(stats_val.has_value());
    REQUIRE(stats_val->is_instance());

    auto* inst = static_cast<nox::ObjInstance*>(stats_val->as_obj());
    const auto exported = vm.get_exported_fields(inst);
    REQUIRE(exported.size() == 3);

    REQUIRE(exported[0].name == "health");
    REQUIRE(exported[0].min.has_value());
    REQUIRE(*exported[0].min == 0.0);
    REQUIRE(exported[0].max.has_value());
    REQUIRE(*exported[0].max == 100.0);
    REQUIRE(exported[0].step.has_value());
    REQUIRE(*exported[0].step == 0.5);
    REQUIRE(exported[0].category == "Combat");
    REQUIRE(exported[0].metadata.at("tooltip") == "Current hit points");

    REQUIRE(exported[1].name == "gravity_bias");
    REQUIRE(exported[1].min.has_value());
    REQUIRE(*exported[1].min == -10.0);
    REQUIRE(exported[1].max.has_value());
    REQUIRE(*exported[1].max == 10.0);
    REQUIRE(exported[1].category == "Movement");

    REQUIRE(exported[2].name == "name");
    REQUIRE_FALSE(exported[2].min.has_value());
    REQUIRE(exported[2].category.empty());
}
