#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string frame_msg(const std::string& json) {
    return "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json;
}

std::string escape_json(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') continue;
        else out.push_back(c);
    }
    return out;
}

} // namespace

TEST_CASE("QoL 1: DebugSession & DAP support Logpoints and Hit-Count Breakpoints", "[qol][debug][dap]") {
    const std::string code =
        "func main()\n"                 // line 1
        "{\n"                           // line 2
        "    var total = 0\n"           // line 3
        "    for i in 1..6\n"           // line 4
        "    {\n"                       // line 5
        "        total += i\n"          // line 6 (logpoint)
        "        let doubled = i * 2\n" // line 7 (hitCondition == 3)
        "        let _keep = doubled\n" // line 8
        "    }\n"                       // line 9
        "    print(total)\n"            // line 10
        "}\n";                          // line 11

    nox::SourceFile source("qol_debug.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));

    nox::DebugSession session;
    session.set_breakpoints({
        nox::BreakpointSpec{6, "", "", "iter={i} total={total}"},
        nox::BreakpointSpec{7, "", "3", ""},
    });

    std::vector<std::string> logs;
    session.set_log_handler([&](std::size_t, const std::string& msg) {
        logs.push_back(msg);
    });

    std::vector<std::string> paused_i;
    session.attach(vm, [&](nox::DebugSession& sess, const nox::DebugState&, std::string_view) {
        if (auto iv = sess.evaluate("i")) paused_i.push_back(iv->value);
        sess.continue_exec();
    });

    REQUIRE(vm.run(&source, &diag, true).has_value());
    // Logpoint fired 5 times WITHOUT pausing!
    REQUIRE(logs.size() == 5);
    CHECK(logs[0] == "iter=1 total=0");
    CHECK(logs[4] == "iter=5 total=10");
    // Hit-count breakpoint paused ONLY on the 3rd hit (`i == 3`)!
    REQUIRE(paused_i.size() == 1);
    CHECK(paused_i[0] == "3");

    // Verify DAP wire protocol exposes supportsLogPoints & supportsHitConditionalBreakpoints
    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_qol_dap";
    std::filesystem::create_directories(tmp_dir);
    const auto script_path = tmp_dir / "logpoint_test.noxl";
    {
        std::ofstream f(script_path, std::ios::binary);
        f << code;
    }
    const std::string p = escape_json(script_path.string());
    std::string input;
    input += frame_msg(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
    input += frame_msg(std::format(R"({{"seq":2,"type":"request","command":"launch","arguments":{{"program":"{}","stopOnEntry":false}}}})", p));
    input += frame_msg(R"({"seq":3,"type":"request","command":"setBreakpoints","arguments":{"breakpoints":[{"line":6,"logMessage":"log i={i}"},{"line":7,"hitCondition":"4"}]}})");
    input += frame_msg(R"({"seq":4,"type":"request","command":"configurationDone"})");
    input += frame_msg(R"({"seq":5,"type":"request","command":"evaluate","arguments":{"expression":"i","frameId":1}})");
    input += frame_msg(R"({"seq":6,"type":"request","command":"continue"})");
    input += frame_msg(R"({"seq":7,"type":"request","command":"disconnect"})");

    std::istringstream in(input);
    std::ostringstream dap_out;
    nox::DapServer server(in, dap_out);
    REQUIRE(server.run() == 0);
    const std::string resp = dap_out.str();
    CHECK(resp.find("\"supportsLogPoints\":true") != std::string::npos);
    CHECK(resp.find("\"supportsHitConditionalBreakpoints\":true") != std::string::npos);
    CHECK(resp.find("log i=1") != std::string::npos);
    CHECK(resp.find("log i=5") != std::string::npos);
    CHECK(resp.find("\"result\":\"4\"") != std::string::npos);
}

TEST_CASE("QoL 2: VMProfiler tracks function call counts, timing, GC runs, and peak fibers", "[qol][profile]") {
    const std::string code = R"(
func add_pair(a: int, b: int) -> int { a + b }
func main()
{
    var sum = 0
    for i in 0..20
    {
        sum = add_pair(sum, i)
    }
    print(sum)
}
)";
    nox::SourceFile source("prof_test.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.set_profiling(true);
    vm.load(std::move(*mod));
    REQUIRE(vm.run(&source, &diag, true).has_value());
    (void)vm.collect_garbage();

    const nox::VMProfileReport rep = vm.profile_report();
    CHECK(rep.instructions > 0);
    CHECK(rep.gc_runs == 1);
    CHECK(rep.peak_fibers >= 1);

    bool saw_add_pair = false;
    bool saw_main = false;
    for (const auto& fn : rep.functions) {
        if (fn.name == "add_pair") {
            saw_add_pair = true;
            CHECK(fn.calls == 20);
            CHECK(fn.inclusive_ms >= 0.0);
        }
        if (fn.name == "main") {
            saw_main = true;
            CHECK(fn.calls == 1);
        }
    }
    CHECK(saw_add_pair);
    CHECK(saw_main);
}

TEST_CASE("QoL 3: Compiler emits warnings for unused vars, unmutated vars, and unreachable code without failing", "[qol][warnings]") {
    const std::string code = R"(
func demo() -> int
{
    let unused_val = 42
    let _ignored = 99
    var never_changed = 10
    var mutated_list: [int] = [1, 2]
    mutated_list.push(3)
    return never_changed + len(mutated_list)
    let dead = 5
}
)";
    nox::SourceFile source("warn_test.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;

    // Warnings must NOT cause type-checking to fail!
    REQUIRE(checker.check(program, diag));
    REQUIRE_FALSE(diag.has_errors());

    const std::string formatted = diag.format_all(source);
    CHECK(formatted.find("unused variable `unused_val`") != std::string::npos);
    CHECK(formatted.find("unused variable `_ignored`") == std::string::npos);
    CHECK(formatted.find("variable `never_changed` is declared `var` but never mutated") != std::string::npos);
    CHECK(formatted.find("variable `mutated_list` is declared `var` but never mutated") == std::string::npos);
    CHECK(formatted.find("unreachable statement") != std::string::npos);
}

TEST_CASE("QoL 4: LSP provides Inlay Hints (inferred types and parameter names)", "[qol][lsp][inlay]") {
    const std::string code =
        "class Hero\n"
        "{\n"
        "    var hp: int = 100\n"
        "}\n"
        "func main()\n"
        "{\n"
        "    let hero = Hero(100)\n"
        "    let blended = lerp(10.0, 20.0, 0.5)\n"
        "    print(\"{hero.hp} {blended}\")\n"
        "}\n";

    std::string input;
    input += frame_msg(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{{"textDocument":{{"uri":"file:///inlay.noxl","languageId":"noxl","version":1,"text":"{}"}}}}}})",
        escape_json(code)
    ));
    input += frame_msg(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/inlayHint","params":{"textDocument":{"uri":"file:///inlay.noxl"}}})");
    input += frame_msg(R"({"jsonrpc":"2.0","id":3,"method":"shutdown","params":null})");
    input += frame_msg(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::LspServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string resp = out.str();
    CHECK(resp.find("\"inlayHintProvider\":true") != std::string::npos);
    CHECK(resp.find("\": Hero\"") != std::string::npos);
    CHECK(resp.find("\": float\"") != std::string::npos);
    CHECK(resp.find("\"a: \"") != std::string::npos);
    CHECK(resp.find("\"b: \"") != std::string::npos);
    CHECK(resp.find("\"t: \"") != std::string::npos);
}

TEST_CASE("QoL 5: LSP provides Ctrl+. Quick Fixes (var->let, prefix _, add <decides>/<suspends>, missing match arm)", "[qol][lsp][codeaction]") {
    const std::string code =
        "enum State { Idle, Run }\n"               // line 0
        "func needs_fixes(s: State) -> int\n"       // line 1
        "{\n"                                       // line 2
        "    var fixed = 5\n"                       // line 3 -> var->let
        "    let unused_x = 1\n"                    // line 4 -> prefix _
        "    (fixed > 0)?\n"                        // line 5 -> add <decides>
        "    sleep(0.1)\n"                          // line 6 -> add <suspends>
        "    match s { State::Idle => fixed }\n"    // line 7 -> missing State::Run
        "}\n";                                      // line 8

    std::string input;
    input += frame_msg(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{{"textDocument":{{"uri":"file:///fixes.noxl","languageId":"noxl","version":1,"text":"{}"}}}}}})",
        escape_json(code)
    ));
    input += frame_msg(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/codeAction","params":{"textDocument":{"uri":"file:///fixes.noxl"},"range":{"start":{"line":0,"character":0},"end":{"line":8,"character":0}}}})");
    input += frame_msg(R"({"jsonrpc":"2.0","id":3,"method":"shutdown","params":null})");
    input += frame_msg(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::LspServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string resp = out.str();
    CHECK(resp.find("\"codeActionProvider\":true") != std::string::npos);
    CHECK(resp.find("Change 'var' to 'let'") != std::string::npos);
    CHECK(resp.find("Prefix unused variable 'unused_x' with '_'") != std::string::npos);
    CHECK(resp.find("Add <decides> effect to enclosing function") != std::string::npos);
    CHECK(resp.find("Add <suspends> effect to enclosing function") != std::string::npos);
    CHECK(resp.find("Add missing match arm 'State::Run'") != std::string::npos);
}
