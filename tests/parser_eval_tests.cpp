#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <memory>
#include <sstream>
#include <string>

namespace {

struct RunResult {
    bool ok = false;
    nox::Value value;
    std::string stdout_text;
    std::string diag_text;
};

RunResult run_noxl(std::string code, bool invoke_main = true) {
    nox::SourceFile source("test.noxl", std::move(code));
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    const auto tokens = lexer.tokenize();
    if (diag.has_errors()) {
        return RunResult{.ok = false, .value = {}, .stdout_text = {}, .diag_text = diag.format_all(source)};
    }

    nox::Parser parser(source, tokens, diag);
    const auto program = parser.parse_program();
    if (diag.has_errors()) {
        return RunResult{.ok = false, .value = {}, .stdout_text = {}, .diag_text = diag.format_all(source)};
    }

    std::ostringstream captured;
    nox::Evaluator eval(captured);
    auto res = eval.execute(source, program, diag, invoke_main);
    if (!res) {
        return RunResult{
            .ok = false,
            .value = {},
            .stdout_text = captured.str(),
            .diag_text = diag.format_all(source),
        };
    }

    return RunResult{
        .ok = true,
        .value = *res,
        .stdout_text = captured.str(),
        .diag_text = {},
    };
}

} // namespace

TEST_CASE("Evaluator respects operator precedence and short-circuit logic", "[eval]") {
    auto r1 = run_noxl("1 + 2 * 3 - 4 / 2");
    REQUIRE(r1.ok);
    REQUIRE(r1.value.to_string() == "5");

    auto r2 = run_noxl("(1 + 2) * (3 + 4)");
    REQUIRE(r2.ok);
    REQUIRE(r2.value.to_string() == "21");

    auto r3 = run_noxl("false && (1 / 0 == 0)");
    REQUIRE(r3.ok);
    REQUIRE(r3.value.to_string() == "false");

    auto r4 = run_noxl("true || (1 / 0 == 0)");
    REQUIRE(r4.ok);
    REQUIRE(r4.value.to_string() == "true");
}

TEST_CASE("Evaluator enforces let immutability and allows var compound mutation", "[eval]") {
    auto good = run_noxl(
        "var hp = 100\n"
        "hp -= 25\n"
        "hp += 10\n"
        "hp\n"
    );
    REQUIRE(good.ok);
    REQUIRE(good.value.to_string() == "85");

    auto bad = run_noxl(
        "let max_hp = 100\n"
        "max_hp = 200\n"
    );
    REQUIRE_FALSE(bad.ok);
    REQUIRE(bad.diag_text.find("immutable variable `max_hp`") != std::string::npos);
    REQUIRE(bad.diag_text.find("declare `max_hp` with `var`") != std::string::npos);
}

TEST_CASE("If expressions and implicit block returns evaluate cleanly", "[eval]") {
    auto res = run_noxl(
        "func classify(x: int) -> string {\n"
        "    if x > 0 {\n"
        "        \"positive\"\n"
        "    } else if x < 0 {\n"
        "        \"negative\"\n"
        "    } else {\n"
        "        \"zero\"\n"
        "    }\n"
        "}\n"
        "print(classify(5), classify(-2), classify(0))\n"
    );
    REQUIRE(res.ok);
    REQUIRE(res.stdout_text == "positive negative zero\n");
}

TEST_CASE("While, loop, break, and continue control flow work properly", "[eval]") {
    auto res = run_noxl(
        "var sum = 0\n"
        "var i = 0\n"
        "loop {\n"
        "    i += 1\n"
        "    if i == 3 {\n"
        "        continue\n"
        "    }\n"
        "    if i > 5 {\n"
        "        break\n"
        "    }\n"
        "    sum += i\n"
        "}\n"
        "sum\n"
    );
    REQUIRE(res.ok);
    REQUIRE(res.value.to_string() == "12");
}

TEST_CASE("Recursive functions and automatic main() invocation work", "[eval]") {
    auto res = run_noxl(
        "func main() {\n"
        "    print(fib(10))\n"
        "}\n"
        "func fib(n: int) -> int {\n"
        "    if n <= 1 { return n }\n"
        "    fib(n - 1) + fib(n - 2)\n"
        "}\n"
    );
    REQUIRE(res.ok);
    REQUIRE(res.stdout_text == "55\n");
}

TEST_CASE("Built-in functions str, len, abs, min, max work", "[eval]") {
    auto res = run_noxl(
        "let s = \"NoxLang\"\n"
        "print(s + \"=\" + str(len(s)), abs(-7), min(4, 9), max(4, 9))\n"
    );
    REQUIRE(res.ok);
    REQUIRE(res.stdout_text == "NoxLang=7 7 4 9\n");
}

TEST_CASE("Evaluator reports clean runtime errors with spans", "[eval][diagnostics]") {
    auto div0 = run_noxl("let x = 10 / 0");
    REQUIRE_FALSE(div0.ok);
    REQUIRE(div0.diag_text.find("division by zero") != std::string::npos);

    auto bad_cond = run_noxl("if 123 { print(\"no\") }");
    REQUIRE_FALSE(bad_cond.ok);
    REQUIRE(bad_cond.diag_text.find("must be `bool`") != std::string::npos);

    auto bad_concat = run_noxl("let s = \"hp: \" + 100");
    REQUIRE_FALSE(bad_concat.ok);
    REQUIRE(bad_concat.diag_text.find("str(...)") != std::string::npos);
}

TEST_CASE("Persistent REPL sessions preserve variables and functions across turns", "[eval][repl]") {
    std::ostringstream captured;
    nox::Evaluator eval(captured);

    auto run_turn = [&](std::string name, std::string code) {
        nox::SourceFile source(std::move(name), std::move(code));
        nox::DiagnosticEngine diag;
        nox::Lexer lex(source, diag);
        auto toks = lex.tokenize();
        REQUIRE_FALSE(diag.has_errors());
        nox::Parser parser(source, toks, diag);
        auto prog = std::make_shared<nox::Program>(parser.parse_program());
        REQUIRE_FALSE(diag.has_errors());
        auto val = eval.execute_owned(source, prog, diag, false);
        REQUIRE(val.has_value());
        return *val;
    };

    (void)run_turn("<repl:1>", "func double(x: int) -> int { x * 2 }");
    (void)run_turn("<repl:2>", "let base = 21");
    auto out = run_turn("<repl:3>", "double(base)");
    REQUIRE(out.to_string() == "42");
}

TEST_CASE("AST printer formats declarations and expressions cleanly", "[parser][ast]") {
    nox::SourceFile source("ast.noxl", "func sq(x: int) -> int { x * x }");
    nox::DiagnosticEngine diag;
    nox::Lexer lex(source, diag);
    auto toks = lex.tokenize();
    nox::Parser parser(source, toks, diag);
    auto prog = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());

    const std::string tree = nox::dump_ast(prog);
    REQUIRE(tree.find("FuncDecl sq(x: int) -> int") != std::string::npos);
    REQUIRE(tree.find("Binary(Star)") != std::string::npos);
}
