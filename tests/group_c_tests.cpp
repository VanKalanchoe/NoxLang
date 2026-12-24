#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string run_vm_source(const std::string& code) {
    nox::SourceFile source("group_c_test.noxl", code);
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

    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_group_c_tests";
    std::filesystem::create_directories(tmp_dir);
    const auto cpp_file = tmp_dir / (tag + ".cpp");
    const auto exe_file = tmp_dir / (tag + ".exe");
    const auto out_file = tmp_dir / (tag + ".out.txt");

    {
        std::ofstream f(cpp_file, std::ios::binary);
        REQUIRE(f.good());
        f << *cpp;
    }

    const std::string build_cmd = std::format(
        "g++ -std=c++23 -O2 \"{}\" -o \"{}\"",
        cpp_file.string(), exe_file.string()
    );
    INFO("Generated C++:\n" << *cpp);
    REQUIRE(std::system(build_cmd.c_str()) == 0);

#ifdef _WIN32
    const std::string run_cmd = std::format(
        "cmd /c \"\"{}\" > \"{}\"\"",
        exe_file.string(), out_file.string()
    );
#else
    const std::string run_cmd = std::format(
        "\"{}\" > \"{}\"",
        exe_file.string(), out_file.string()
    );
#endif
    REQUIRE(std::system(run_cmd.c_str()) == 0);

    std::ifstream out_f(out_file, std::ios::binary);
    std::ostringstream buf;
    buf << out_f.rdbuf();
    std::string out = buf.str();
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    return out;
}

std::string check_error_output(const std::string& code) {
    nox::SourceFile source("group_c_err.noxl", code);
    nox::DiagnosticEngine diag;

    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    if (!diag.has_errors()) {
        nox::TypeChecker checker;
        (void)checker.check(program, diag);
    }
    return diag.format_all(source);
}

std::string lsp_frame(const std::string& json) {
    return "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json;
}

} // namespace

TEST_CASE("C1: Formatter enforces Allman braces ({ on next line), preserves comments, and is idempotent", "[group_c][fmt]") {
    const std::string messy =
        "// Header comment\n"
        "func greet(name: string) {\n"
        "  // Inner comment\n"
        "let msg = \"hello {name}\"\n"
        "        if true {\n"
        "print(msg)\n"
        "  } else {\n"
        "print(\"nope\")\n"
        "  }\n"
        "\n\n\n"
        "}\n";

    const std::string formatted = nox::format_source(messy);
    CHECK(formatted.find("// Header comment\nfunc greet(name: string)\n{\n") != std::string::npos);
    CHECK(formatted.find("    // Inner comment\n") != std::string::npos);
    CHECK(formatted.find("    let msg = \"hello {name}\"\n") != std::string::npos);
    CHECK(formatted.find("    if true\n    {\n        print(msg)\n    }\n    else\n    {\n        print(\"nope\")\n    }\n") != std::string::npos);
    CHECK(formatted.find("\n\n\n") == std::string::npos);
    CHECK(nox::format_source(formatted) == formatted);
}

TEST_CASE("C2: String interpolation format specifiers match across VM and Native C++23", "[group_c][format]") {
    const std::string code = R"(
func main() {
    let hp = 98.456
    let id = 7
    let color = 255
    let tag = "hi"
    print("hp={hp:.1} id={id:04} hex={color:x} HEX={color:X} tag=[{tag:>5}]")
}
)";
    const std::string expected = "hp=98.5 id=0007 hex=ff HEX=FF tag=[   hi]\n";
    CHECK(run_vm_source(code) == expected);
    CHECK(run_native_source(code, "c2_format") == expected);
}

TEST_CASE("C2: from_json<T> deserializes structs, arrays, and fails cleanly on invalid JSON (VM + Native)", "[group_c][json]") {
    const std::string code = R"(
@persistable
struct SaveData {
    let name: string
    let level: int
    let hp: float
    let alive: bool
    let scores: [int]
}

func main() {
    let orig = SaveData("Nox", 12, 87.5, true, [10, 20, 30])
    let encoded = to_json(orig)
    if let loaded = from_json<SaveData>(encoded) {
        print("{loaded.name}:{loaded.level}:{loaded.hp:.1}:{loaded.alive}:{len(loaded.scores)}:{loaded.scores[2]}")
    } else {
        print("decode-failed")
    }

    if let bad = from_json<SaveData>("not-valid-json") {
        print("unexpected:{bad.name}")
    } else {
        print("bad-json-handled")
    }
}
)";
    const std::string expected = "Nox:12:87.5:true:3:30\nbad-json-handled\n";
    CHECK(run_vm_source(code) == expected);
    CHECK(run_native_source(code, "c2_from_json") == expected);
}

TEST_CASE("C3: Constrained generics <T: Interface> allow conforming types (VM + Native)", "[group_c][generics]") {
    const std::string code = R"(
interface Damageable {
    func take_damage(amount: int) -> int
}

class Hero : Damageable {
    var hp: int = 100
    func take_damage(amount: int) -> int {
        self.hp = self.hp - amount
        self.hp
    }
}

class Arena<T: Damageable> {
    var fighter: T
    func strike(dmg: int) -> int {
        self.fighter.take_damage(dmg)
    }
}

func hit<T: Damageable>(target: T, dmg: int) -> int {
    target.take_damage(dmg)
}

func main() {
    let h = Hero(100)
    let after1 = hit<Hero>(h, 25)
    let arena = Arena<Hero>(h)
    let after2 = arena.strike(15)
    print("{after1},{after2}")
}
)";
    const std::string expected = "75,60\n";
    CHECK(run_vm_source(code) == expected);
    CHECK(run_native_source(code, "c3_constrained_generics") == expected);
}

TEST_CASE("C3: Constrained generics reject types that do not implement the interface", "[group_c][generics]") {
    const std::string code = R"(
interface Damageable {
    func take_damage(amount: int) -> int
}

class Rock {
    var weight: int = 50
}

func hit<T: Damageable>(target: T, dmg: int) -> int {
    target.take_damage(dmg)
}

func main() {
    let r = Rock(50)
    let _ = hit<Rock>(r, 10)
}
)";
    const std::string err = check_error_output(code);
    CHECK(err.find("Damageable") != std::string::npos);
    CHECK(err.find("Rock") != std::string::npos);
}

TEST_CASE("C4: seed_rand produces deterministic sequences in VM and Native C++23", "[group_c][rng]") {
    const std::string code = R"(
func main() {
    seed_rand(1337)
    let a1 = rand_int(1, 1000)
    let a2 = rand_int(1, 1000)
    let af = rand_float()

    seed_rand(1337)
    let b1 = rand_int(1, 1000)
    let b2 = rand_int(1, 1000)
    let bf = rand_float()

    print("{a1 == b1},{a2 == b2},{af == bf}")
}
)";
    const std::string expected = "true,true,true\n";
    CHECK(run_vm_source(code) == expected);
    CHECK(run_native_source(code, "c4_seed_rand") == expected);
}

TEST_CASE("C5: LSP supports formatting, signatureHelp, and rename", "[group_c][lsp]") {
    const std::string doc_text =
        "func calc(a: int, b: int) -> int {\n"
        "let total = a + b\n"
        "return total\n"
        "}\n"
        "func main() {\n"
        "let x = calc(1, 2)\n"
        "let y = lerp(0.0, 1.0, 0.5)\n"
        "}\n";

    // JSON-escape newlines for didOpen
    std::string escaped;
    for (char c : doc_text) {
        if (c == '\n') escaped += "\\n";
        else escaped.push_back(c);
    }

    std::string input;
    input += lsp_frame(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    input += lsp_frame(
        R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///test.noxl","languageId":"noxl","version":1,"text":")" +
        escaped + R"("}}})"
    );
    input += lsp_frame(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/formatting","params":{"textDocument":{"uri":"file:///test.noxl"}}})");
    // Cursor inside `calc(1, 2)` after the comma -> line 5, char 16 -> activeParameter should be 1
    input += lsp_frame(R"({"jsonrpc":"2.0","id":3,"method":"textDocument/signatureHelp","params":{"textDocument":{"uri":"file:///test.noxl"},"position":{"line":5,"character":16}}})");
    // Cursor inside `lerp(0.0, 1.0, 0.5)` after 2nd comma -> line 6, char 24 -> activeParameter should be 2
    input += lsp_frame(R"({"jsonrpc":"2.0","id":4,"method":"textDocument/signatureHelp","params":{"textDocument":{"uri":"file:///test.noxl"},"position":{"line":6,"character":24}}})");
    // Rename `total` -> `sum` at line 1, char 5
    input += lsp_frame(R"({"jsonrpc":"2.0","id":5,"method":"textDocument/rename","params":{"textDocument":{"uri":"file:///test.noxl"},"position":{"line":1,"character":5},"newName":"sum"}})");
    input += lsp_frame(R"({"jsonrpc":"2.0","id":6,"method":"shutdown","params":null})");
    input += lsp_frame(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::LspServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string resp = out.str();
    CHECK(resp.find("\"documentFormattingProvider\":true") != std::string::npos);
    CHECK(resp.find("\"renameProvider\":true") != std::string::npos);
    CHECK(resp.find("\"signatureHelpProvider\"") != std::string::npos);
    // Formatting edit contains 4-space indented `let total`
    CHECK(resp.find("    let total = a + b") != std::string::npos);
    // User function signature help + activeParameter 1
    CHECK(resp.find("func calc(a: int, b: int) -> int") != std::string::npos);
    CHECK(resp.find("\"activeParameter\":1") != std::string::npos);
    // Builtin signature help + activeParameter 2
    CHECK(resp.find("func lerp(a: float, b: float, t: float) -> float") != std::string::npos);
    CHECK(resp.find("\"activeParameter\":2") != std::string::npos);
    // Rename workspace edit replaces `total` with `sum`
    CHECK(resp.find("\"newText\":\"sum\"") != std::string::npos);
}
