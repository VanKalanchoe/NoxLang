#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <fstream>
#include <sstream>
#include <string>

namespace {

struct CheckedRun {
    bool type_ok = false;
    bool run_ok = false;
    nox::Value value;
    std::string stdout_text;
    std::string diag_text;
};

CheckedRun check_and_run(std::string code, bool invoke_main = true) {
    nox::SourceFile source("sema_test.noxl", std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        CheckedRun out;
        out.diag_text = diag.format_all(source);
        return out;
    }

    nox::Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();
    if (diag.has_errors()) {
        CheckedRun out;
        out.diag_text = diag.format_all(source);
        return out;
    }

    nox::TypeChecker checker;
    if (!checker.check(program, diag)) {
        CheckedRun out;
        out.diag_text = diag.format_all(source);
        return out;
    }

    std::ostringstream captured;
    nox::Evaluator eval(captured);
    auto res = eval.execute(source, program, diag, invoke_main);
    if (!res) {
        CheckedRun out;
        out.type_ok = true;
        out.stdout_text = captured.str();
        out.diag_text = diag.format_all(source);
        return out;
    }

    return CheckedRun{
        .type_ok = true,
        .run_ok = true,
        .value = *res,
        .stdout_text = captured.str(),
        .diag_text = {},
    };
}

} // namespace

TEST_CASE("TypeChecker catches static type mismatches before execution", "[sema]") {
    SECTION("Variable initializer type mismatch") {
        auto r = check_and_run("let x: int = \"hello\"");
        REQUIRE_FALSE(r.type_ok);
        REQUIRE(r.diag_text.find("cannot initialize `x` of type `int` with value of type `string`") != std::string::npos);
    }

    SECTION("Function argument and return type mismatch") {
        auto r = check_and_run(
            "func add(a: int, b: int) -> int { a + b }\n"
            "let bad = add(1, \"two\")\n"
        );
        REQUIRE_FALSE(r.type_ok);
        REQUIRE(r.diag_text.find("argument 2 of `add` expects `int`, got `string`") != std::string::npos);

        auto r2 = check_and_run("func broken() -> int { return \"nope\" }");
        REQUIRE_FALSE(r2.type_ok);
        REQUIRE(r2.diag_text.find("return type mismatch: expected `int`, got `string`") != std::string::npos);
    }

    SECTION("If/else branch type incompatibility") {
        auto r = check_and_run("let x = if true { 1 } else { \"one\" }");
        REQUIRE_FALSE(r.type_ok);
        REQUIRE(r.diag_text.find("incompatible types `int` and `string`") != std::string::npos);
    }

    SECTION("Break/continue outside loop and return outside function") {
        auto r = check_and_run("break\ncontinue\nreturn 1");
        REQUIRE_FALSE(r.type_ok);
        REQUIRE(r.diag_text.find("`break` can only be used inside a loop") != std::string::npos);
        REQUIRE(r.diag_text.find("`continue` can only be used inside a loop") != std::string::npos);
        REQUIRE(r.diag_text.find("`return` can only be used inside a function") != std::string::npos);
    }
}

TEST_CASE("Struct has true value semantics and respects let immutability", "[sema][struct]") {
    auto res = check_and_run(
        "struct Vec2 {\n"
        "    x: float = 0.0\n"
        "    y: float = 0.0\n"
        "    func dot(other: Vec2) -> float {\n"
        "        self.x * other.x + self.y * other.y\n"
        "    }\n"
        "}\n"
        "func main() {\n"
        "    let a = Vec2(3.0, 4.0)\n"
        "    var b = a\n"
        "    b.x = 10.0\n"
        "    print(a.x, b.x, a.dot(Vec2(1.0, 2.0)))\n"
        "}\n"
    );
    REQUIRE(res.type_ok);
    REQUIRE(res.run_ok);
    REQUIRE(res.stdout_text == "3 10 11\n");

    // Mutating a field on a `let` struct must be rejected at compile time!
    auto bad = check_and_run(
        "struct Vec2 { x: float, y: float }\n"
        "let p = Vec2(1.0, 2.0)\n"
        "p.x = 5.0\n"
    );
    REQUIRE_FALSE(bad.type_ok);
    REQUIRE(bad.diag_text.find("cannot mutate field `x` of immutable struct `p`") != std::string::npos);
}

TEST_CASE("Class and component have reference semantics, methods, @export, and let fields", "[sema][class]") {
    auto res = check_and_run(
        "component Player {\n"
        "    @export var hp: float = 100.0\n"
        "    let max_hp: float = 100.0\n"
        "    signal on_hit(dmg: float)\n"
        "    func damage(amount: float) {\n"
        "        self.hp -= amount\n"
        "    }\n"
        "}\n"
        "func main() {\n"
        "    let p = Player()\n"
        "    let alias = p\n"
        "    alias.damage(35.0)\n"
        "    print(p.hp, alias.hp, p.max_hp)\n"
        "}\n"
    );
    REQUIRE(res.type_ok);
    REQUIRE(res.run_ok);
    REQUIRE(res.stdout_text == "65 65 100\n");

    // Mutating a `let` field inside a class must fail at compile time!
    auto bad_field = check_and_run(
        "class Stats { let cap: int = 10 }\n"
        "let s = Stats()\n"
        "s.cap = 20\n"
    );
    REQUIRE_FALSE(bad_field.type_ok);
    REQUIRE(bad_field.diag_text.find("cannot assign to immutable field `Stats.cap`") != std::string::npos);
}

TEST_CASE("Verse-style <decides>, ?, and if let enforce failure safety at compile time and runtime", "[sema][decides]") {
    SECTION("Safe division, chaining with ?, and if let handling") {
        auto res = check_and_run(
            "func safe_div(a: float, b: float) <decides> -> float {\n"
            "    (b != 0.0)?\n"
            "    a / b\n"
            "}\n"
            "func half_div(a: float, b: float) <decides> -> float {\n"
            "    let q = safe_div(a, b)?\n"
            "    q * 0.5\n"
            "}\n"
            "func main() {\n"
            "    let ok_val = if let x = half_div(20.0, 2.0) { x } else { -1.0 }\n"
            "    let fail_val = if let x = half_div(20.0, 0.0) { x } else { -1.0 }\n"
            "    print(ok_val, fail_val)\n"
            "}\n"
        );
        REQUIRE(res.type_ok);
        REQUIRE(res.run_ok);
        REQUIRE(res.stdout_text == "5 -1\n");
    }

    SECTION("Calling a <decides> function bare outside failure context is a compile error") {
        auto bad = check_and_run(
            "func safe_div(a: float, b: float) <decides> -> float {\n"
            "    (b != 0.0)?\n"
            "    a / b\n"
            "}\n"
            "let x = safe_div(10.0, 2.0)\n"
        );
        REQUIRE_FALSE(bad.type_ok);
        REQUIRE(bad.diag_text.find("has `<decides>` effect and may fail") != std::string::npos);
    }

    SECTION("Using ? outside a <decides> function is a compile error") {
        auto bad = check_and_run(
            "func normal(x: int) -> int {\n"
            "    (x > 0)?\n"
            "    x\n"
            "}\n"
        );
        REQUIRE_FALSE(bad.type_ok);
        REQUIRE(bad.diag_text.find("`?` can only be used inside a `<decides>` function") != std::string::npos);
    }
}

TEST_CASE("TypeChecker preserves @export metadata for Noxiouse inspector reflection", "[sema][metadata]") {
    nox::SourceFile source("meta.noxl",
        "component Light {\n"
        "    @export var intensity: float = 1.5\n"
        "    var hidden: int = 0\n"
        "}\n"
    );
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();

    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));

    const auto* def = checker.lookup_type_def("Light");
    REQUIRE(def != nullptr);
    REQUIRE(def->fields.size() == 2u);
    REQUIRE(def->fields[0].name == "intensity");
    REQUIRE(def->fields[0].attributes.size() == 1u);
    REQUIRE(def->fields[0].attributes[0] == "export");
    REQUIRE(def->fields[1].attributes.empty());
}

TEST_CASE("Example scripts hello.noxl, fibonacci.noxl, and combat_sim.noxl type-check and run", "[examples]") {
    auto read_example = [](const char* rel_path) {
        std::ifstream f(std::string(NOX_SOURCE_DIR) + "/" + rel_path, std::ios::binary);
        REQUIRE(f.good());
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };

    auto hello = check_and_run(read_example("examples/hello.noxl"));
    REQUIRE(hello.type_ok);
    REQUIRE(hello.run_ok);
    REQUIRE(hello.stdout_text.find("Hello, Noxiouse!") != std::string::npos);

    auto fib = check_and_run(read_example("examples/fibonacci.noxl"));
    REQUIRE(fib.type_ok);
    REQUIRE(fib.run_ok);
    REQUIRE(fib.stdout_text.find("fib(9) = 34") != std::string::npos);

    auto combat = check_and_run(read_example("examples/combat_sim.noxl"));
    REQUIRE(combat.type_ok);
    REQUIRE(combat.run_ok);
    REQUIRE(combat.stdout_text.find("origin: Vec3(x: 1, y: 2, z: 3) length_sq: 14") != std::string::npos);
    REQUIRE(combat.stdout_text.find("hero after damage: Hero { name: Aria, health: 75, mana: 50, max_health: 100 }") != std::string::npos);
    REQUIRE(combat.stdout_text.find("Cast fireball! Remaining mana: 20") != std::string::npos);
    REQUIRE(combat.stdout_text.find("Not enough mana for ultimate! Current mana: 20") != std::string::npos);
    REQUIRE(combat.stdout_text.find("safe_div(10, 0) fallback: -1") != std::string::npos);
}
