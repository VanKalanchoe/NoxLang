#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

struct CoreRun {
    bool type_ok = false;
    bool run_ok = false;
    std::string stdout_text;
    std::string diag_text;
};

CoreRun run_vm_checked(std::string code) {
    nox::SourceFile src("core_test.noxl", std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lex(src, diag);
    auto toks = lex.tokenize();
    if (diag.has_errors()) {
        CoreRun r;
        r.diag_text = diag.format_all(src);
        return r;
    }

    nox::Parser parser(src, toks, diag);
    auto prog = parser.parse_program();
    if (diag.has_errors()) {
        CoreRun r;
        r.diag_text = diag.format_all(src);
        return r;
    }

    nox::TypeChecker checker;
    if (!checker.check(prog, diag)) {
        CoreRun r;
        r.diag_text = diag.format_all(src);
        return r;
    }

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(src, prog, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    auto res = vm.run(&src, &diag, true);
    return CoreRun{
        .type_ok = true,
        .run_ok = res.has_value(),
        .stdout_text = out.str(),
        .diag_text = diag.format_all(src),
    };
}

} // namespace

TEST_CASE("Lists support literals, indexing, push/pop/len, and GC tracing", "[core][list]") {
    auto r = run_vm_checked(
        "func main() {\n"
        "    var nums: [int] = [10, 20, 30]\n"
        "    nums.push(40)\n"
        "    nums[1] += 5\n"
        "    let last = nums.pop()\n"
        "    print(nums, nums.len(), last, nums.is_empty())\n"
        "    var empty: List<string> = []\n"
        "    print(empty.is_empty(), len(nums))\n"
        "}\n"
    );
    REQUIRE(r.type_ok);
    REQUIRE(r.run_ok);
    REQUIRE(r.stdout_text == "[10, 25, 30] 3 40 false\ntrue 3\n");

    // Static type check rejects pushing wrong element type
    auto bad = run_vm_checked(
        "var nums: [int] = [1, 2]\n"
        "nums.push(\"oops\")\n"
    );
    REQUIRE_FALSE(bad.type_ok);
    REQUIRE(bad.diag_text.find("cannot push `string` into `[int]`") != std::string::npos);
}

TEST_CASE("For..in loops iterate over ranges and lists with break and continue", "[core][for]") {
    auto r = run_vm_checked(
        "func main() {\n"
        "    var sum = 0\n"
        "    for i in 1..7 {\n"
        "        if i == 3 { continue }\n"
        "        if i == 6 { break }\n"
        "        sum += i\n"
        "    }\n"
        "    var words = [\"Nox\", \"Lang\", \"!\"]\n"
        "    var joined = \"\"\n"
        "    for w in words {\n"
        "        joined += w\n"
        "    }\n"
        "    print(sum, joined)\n"
        "}\n"
    );
    REQUIRE(r.type_ok);
    REQUIRE(r.run_ok);
    REQUIRE(r.stdout_text == "12 NoxLang!\n"); // 1 + 2 + 4 + 5 = 12
}

TEST_CASE("Enum and match enforce exhaustiveness and evaluate expression arms", "[core][enum][match]") {
    auto r = run_vm_checked(
        "enum Color { Red, Green, Blue }\n"
        "func code(c: Color) -> int {\n"
        "    match c {\n"
        "        Color::Red => 1\n"
        "        Color::Green => 2\n"
        "        Color::Blue => 3\n"
        "    }\n"
        "}\n"
        "func label(n: int) -> string {\n"
        "    match n {\n"
        "        1 => \"one\"\n"
        "        2 => \"two\"\n"
        "        _ => \"other\"\n"
        "    }\n"
        "}\n"
        "func main() {\n"
        "    print(Color::Green, code(Color::Blue), label(2), label(99))\n"
        "}\n"
    );
    REQUIRE(r.type_ok);
    REQUIRE(r.run_ok);
    REQUIRE(r.stdout_text == "Color::Green 3 two other\n");

    // Non-exhaustive enum match without wildcard must fail at compile time!
    auto bad = run_vm_checked(
        "enum Color { Red, Green, Blue }\n"
        "func broken(c: Color) -> int {\n"
        "    match c {\n"
        "        Color::Red => 1\n"
        "        Color::Green => 2\n"
        "    }\n"
        "}\n"
    );
    REQUIRE_FALSE(bad.type_ok);
    REQUIRE(bad.diag_text.find("non-exhaustive `match` on enum `Color`: missing variant `Color::Blue`") != std::string::npos);
}

TEST_CASE("ModuleLoader resolves multi-file imports and runs modules_and_match.noxl", "[core][import]") {
    const auto entry = std::filesystem::path(NOX_SOURCE_DIR) / "examples" / "modules_and_match.noxl";
    nox::DiagnosticEngine diag;
    nox::ModuleLoader loader;
    auto loaded = loader.load(entry, diag);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->sources.size() == 2u);

    nox::TypeChecker checker;
    REQUIRE(checker.check(loaded->program, diag));

    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(loaded->entry_source(), loaded->program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&loaded->entry_source(), &diag, true).has_value());

    const std::string text = out.str();
    REQUIRE(text.find("Vec2 length_sq: 25") != std::string::npos);
    REQUIRE(text.find("scores: [15, 20, 30, 40] count: 4 sum: 105") != std::string::npos);
    REQUIRE(text.find("sum(1..6): 15") != std::string::npos);
    REQUIRE(text.find("AIState::Chase -> speed: 7.5") != std::string::npos);
}
