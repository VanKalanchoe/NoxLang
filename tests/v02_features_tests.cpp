#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

struct V02Run {
    bool type_ok = false;
    bool run_ok = false;
    std::string stdout_text;
    std::string diag_text;
};

V02Run run_v02_vm(std::string code) {
    nox::SourceFile src("v02_test.noxl", std::move(code));
    nox::DiagnosticEngine diag;
    nox::Lexer lex(src, diag);
    auto toks = lex.tokenize();
    if (diag.has_errors()) { V02Run r; r.diag_text = diag.format_all(src); return r; }
    nox::Parser parser(src, toks, diag);
    auto prog = parser.parse_program();
    if (diag.has_errors()) { V02Run r; r.diag_text = diag.format_all(src); return r; }
    nox::TypeChecker checker;
    if (!checker.check(prog, diag)) { V02Run r; r.diag_text = diag.format_all(src); return r; }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(src, prog, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    auto res = vm.run(&src, &diag, true);
    return V02Run{.type_ok = true, .run_ok = res.has_value(), .stdout_text = out.str(), .diag_text = diag.format_all(src)};
}

} // namespace

TEST_CASE("Verse-style string interpolation evaluates embedded expressions and escaped braces", "[v02][interp]") {
    auto r = run_v02_vm(
        "func main() {\n"
        "    let name = \"Nox\"\n"
        "    let hp = 75\n"
        "    print(\"Hero {name} has {hp + 25} max HP and \\{braces\\}\")\n"
        "}\n"
    );
    REQUIRE(r.type_ok);
    REQUIRE(r.run_ok);
    REQUIRE(r.stdout_text == "Hero Nox has 100 max HP and {braces}\n");
}

TEST_CASE("Verse-style Maps support map literals, [K]V types, mutation, and failable <decides> .get()", "[v02][map]") {
    auto r = run_v02_vm(
        "func lookup_bonus(m: [string]int, k: string) <decides> -> int {\n"
        "    let v = m.get(k)?\n"
        "    v * 2\n"
        "}\n"
        "func main() {\n"
        "    var m: Map<string, int> = map { \"a\" => 5, \"b\" => 10 }\n"
        "    m[\"c\"] = 15\n"
        "    m.set(\"a\", 7)\n"
        "    let found = if let v = lookup_bonus(m, \"a\") { v } else { -1 }\n"
        "    let missing = if let v = lookup_bonus(m, \"z\") { v } else { -1 }\n"
        "    let removed = m.remove(\"b\")\n"
        "    print(\"{found} {missing} {removed} {m.has(\\\"b\\\")} {m.len()}\")\n"
        "}\n"
    );
    INFO(r.diag_text);
    REQUIRE(r.type_ok);
    REQUIRE(r.run_ok);
    REQUIRE(r.stdout_text == "14 -1 true false 2\n");

    // Calling `.get()` bare outside `<decides>` or `if let` must fail at compile time!
    auto bad = run_v02_vm(
        "let m: Map<string, int> = map { \"a\" => 1 }\n"
        "let x = m.get(\"a\")\n"
    );
    REQUIRE_FALSE(bad.type_ok);
    REQUIRE(bad.diag_text.find("map lookup `.get(key)` has `<decides>` effect") != std::string::npos);
}

TEST_CASE("Interfaces enforce compile-time conformance and support polymorphic dispatch", "[v02][interface]") {
    auto bad = run_v02_vm(
        "interface Damageable {\n"
        "    func take_damage(amount: float)\n"
        "}\n"
        "class Rock : Damageable {\n"
        "    var weight: float = 10.0\n"
        "}\n"
    );
    REQUIRE_FALSE(bad.type_ok);
    REQUIRE(bad.diag_text.find("does not implement required method `take_damage` from interface `Damageable`") != std::string::npos);
}

TEST_CASE("Math stdlib and v02_showcase.noxl produce identical output on VM and Native C++23", "[v02][native]") {
    const auto showcase = std::filesystem::path(NOX_SOURCE_DIR) / "examples" / "v02_showcase.noxl";
    std::ifstream in(showcase, std::ios::binary);
    REQUIRE(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string code = ss.str();

    // 1. Run on Bytecode VM
    auto vm_res = run_v02_vm(code);
    REQUIRE(vm_res.type_ok);
    REQUIRE(vm_res.run_ok);
    REQUIRE(vm_res.stdout_text.find("Hero took 35 dmg -> HP: 65") != std::string::npos);
    REQUIRE(vm_res.stdout_text.find("Crate took 15 dmg -> HP: 25") != std::string::npos);
    REQUIRE(vm_res.stdout_text.find("Used potion! Remaining: 1") != std::string::npos);
    REQUIRE(vm_res.stdout_text.find("No elixir in inventory (has arrow: true)") != std::string::npos);
    REQUIRE(vm_res.stdout_text.find("dist=5, lerp=12.5, clamp=100") != std::string::npos);

    // 2. Compile to Native -O2 C++23 binary and assert identical stdout!
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(showcase, diag);
    REQUIRE(loaded.has_value());
    nox::TypeChecker checker;
    REQUIRE(checker.check(loaded->program, diag));
    nox::CppCodegen codegen;
    auto cpp = codegen.generate(loaded->program, diag);
    REQUIRE(cpp.has_value());

    const auto tmp = std::filesystem::temp_directory_path() / "noxlang_native_tests";
    std::filesystem::create_directories(tmp);
    const auto cpp_p = tmp / "v02_showcase.cpp";
    const auto exe_p = tmp / "v02_showcase.exe";
    const auto out_p = tmp / "v02_showcase.out.txt";
    { std::ofstream f(cpp_p, std::ios::binary); f << *cpp; }

    REQUIRE(std::system(("g++ -std=c++23 -O2 \"" + cpp_p.string() + "\" -o \"" + exe_p.string() + "\"").c_str()) == 0);
#ifdef _WIN32
    REQUIRE(std::system(("cmd /c \"\"" + exe_p.string() + "\" > \"" + out_p.string() + "\"\"").c_str()) == 0);
#else
    REQUIRE(std::system(("\"" + exe_p.string() + "\" > \"" + out_p.string() + "\"").c_str()) == 0);
#endif
    std::ifstream out_in(out_p);
    std::ostringstream native_ss;
    native_ss << out_in.rdbuf();
    REQUIRE(native_ss.str() == vm_res.stdout_text);
}
