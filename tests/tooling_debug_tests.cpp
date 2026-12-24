#include <catch2/catch_test_macros.hpp>

#include "nox/nox.hpp"

#include <cstdlib>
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

std::string escape_json_str(std::string_view s) {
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

std::string path_to_file_uri(const std::filesystem::path& p) {
    std::string g = std::filesystem::weakly_canonical(p).generic_string();
    return (!g.empty() && g.front() != '/') ? ("file:///" + g) : ("file://" + g);
}

} // namespace

TEST_CASE("DebugSession C++ API supports conditional breakpoints, watch eval, expandable objects, and stepOut", "[tooling][debug]") {
    const std::string code =
        "let global_bonus = 7\n"                      // line 1
        "class Hero {\n"                              // line 2
        "    var name: string\n"                      // line 3
        "    var hp: int\n"                           // line 4
        "    var scores: [int]\n"                     // line 5
        "}\n"                                         // line 6
        "func inner_helper(h: Hero, i: int) -> int {\n" // line 7
        "    let boosted = h.hp + i\n"                // line 8
        "    let final_val = boosted + global_bonus\n" // line 9
        "    final_val\n"                             // line 10
        "}\n"                                         // line 11
        "func main() {\n"                             // line 12
        "    let hero = Hero(\"Aria\", 100, [10, 20, 30])\n" // line 13
        "    var acc = 0\n"                           // line 14
        "    for i in 1..5 {\n"                       // line 15
        "        acc += inner_helper(hero, i)\n"      // line 16
        "    }\n"                                     // line 17
        "    print(acc)\n"                            // line 18
        "}\n";                                        // line 19

    nox::SourceFile source("debug_session_test.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    REQUIRE_FALSE(diag.has_errors());
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    REQUIRE_FALSE(diag.has_errors());
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));
    nox::BytecodeCompiler compiler;
    auto mod = compiler.compile(source, program, diag);
    REQUIRE(mod.has_value());

    std::ostringstream out;
    nox::VM vm(out);
    vm.load(std::move(*mod));

    nox::DebugSession session;
    // Conditional breakpoint on line 9 inside `inner_helper`: pause ONLY when `i == 3`
    session.set_breakpoint(9, "i == 3");

    std::vector<std::size_t> stopped_lines;
    std::vector<std::string> stopped_funcs;
    bool checked_watch_and_expand = false;

    session.attach(vm, [&](nox::DebugSession& sess, const nox::DebugState& state, std::string_view reason) {
        stopped_lines.push_back(state.line);
        REQUIRE_FALSE(state.frames.empty());
        stopped_funcs.push_back(state.frames.front().function_name);

        if (reason == "breakpoint" && state.line == 9) {
            // Watch expressions against locals + globals
            auto w1 = sess.evaluate("h.hp + i + global_bonus");
            REQUIRE(w1.has_value());
            CHECK(w1->value == "110");

            auto w2 = sess.evaluate("h.name == \"Aria\" && len(h.scores) == 3");
            REQUIRE(w2.has_value());
            CHECK(w2->value == "true");

            auto w3 = sess.evaluate("h.scores[1]");
            REQUIRE(w3.has_value());
            CHECK(w3->value == "20");

            // Expand `h` (Hero) -> fields (`name`, `hp`, `scores`) -> nested `scores` list
            const nox::DebugVariable* h_var = nullptr;
            for (const auto& lv : state.frames.front().locals) {
                if (lv.name == "h") h_var = &lv;
            }
            REQUIRE(h_var != nullptr);
            REQUIRE(nox::is_expandable_debug_value(h_var->raw));
            const int href = sess.register_value_ref(h_var->raw);
            REQUIRE(href > 0);
            const auto h_children = sess.children_for_ref(href);
            REQUIRE(h_children.size() == 3);
            CHECK(h_children[0].name == "name");
            CHECK(h_children[0].value == "Aria");
            CHECK(h_children[1].name == "hp");
            CHECK(h_children[1].value == "100");
            CHECK(h_children[2].name == "scores");

            const int sref = sess.register_value_ref(h_children[2].raw);
            REQUIRE(sref > 0);
            const auto score_elems = sess.children_for_ref(sref);
            REQUIRE(score_elems.size() == 3);
            CHECK(score_elems[2].name == "[2]");
            CHECK(score_elems[2].value == "30");

            // Globals snapshot includes `global_bonus`
            bool saw_global = false;
            for (const auto& g : state.globals) {
                if (g.name == "global_bonus" && g.value == "7") saw_global = true;
            }
            CHECK(saw_global);

            checked_watch_and_expand = true;
            // Step OUT of `inner_helper` back into `main`!
            sess.step_out();
        } else {
            // After stepping out into `main`, continue to completion
            sess.continue_exec();
        }
    });

    auto res = vm.run(&source, &diag, true);
    REQUIRE(res.has_value());
    CHECK(checked_watch_and_expand);
    // Must pause once at conditional breakpoint (inner_helper line 9 when i==3) and once after stepOut back in `main`!
    REQUIRE(stopped_funcs.size() == 2);
    CHECK(stopped_funcs[0] == "inner_helper");
    CHECK(stopped_funcs[1] == "main");
}

TEST_CASE("DapServer supports conditional breakpoints, evaluate, expandable variables, and stepOut", "[tooling][dap]") {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_dap_upgrade_test";
    std::filesystem::create_directories(tmp_dir);
    const auto script_path = tmp_dir / "dap_test.noxl";
    {
        std::ofstream f(script_path, std::ios::binary);
        f << "struct Stats {\n"                 // line 1
          << "    let hp: int\n"                // line 2
          << "    let mp: int\n"                // line 3
          << "}\n"                              // line 4
          << "func calc(st: Stats, i: int) -> int {\n" // line 5
          << "    let total = st.hp + i\n"      // line 6
          << "    total\n"                      // line 7
          << "}\n"                              // line 8
          << "func main() {\n"                  // line 9
          << "    let s = Stats(50, 25)\n"      // line 10
          << "    var sum = 0\n"                // line 11
          << "    for i in 1..4 {\n"            // line 12
          << "        sum += calc(s, i)\n"      // line 13
          << "    }\n"                          // line 14
          << "    print(sum)\n"                 // line 15
          << "}\n";                             // line 16
    }

    const std::string p = escape_json_str(script_path.string());
    std::string input;
    input += frame_msg(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
    input += frame_msg(std::format(R"({{"seq":2,"type":"request","command":"launch","arguments":{{"program":"{}","stopOnEntry":false}}}})", p));
    input += frame_msg(R"({"seq":3,"type":"request","command":"setBreakpoints","arguments":{"breakpoints":[{"line":7,"condition":"i == 2"}]}})");
    input += frame_msg(R"({"seq":4,"type":"request","command":"configurationDone"})");
    // Once paused at line 7 with i == 2: inspect scopes, locals, evaluate watch, then stepOut, then continue
    input += frame_msg(R"({"seq":5,"type":"request","command":"scopes","arguments":{"frameId":1}})");
    input += frame_msg(R"({"seq":6,"type":"request","command":"variables","arguments":{"variablesReference":1}})");
    input += frame_msg(R"({"seq":7,"type":"request","command":"evaluate","arguments":{"expression":"st.hp + st.mp + i","frameId":1}})");
    // `st` is the first expandable variable registered in locals -> ref 100000
    input += frame_msg(R"({"seq":8,"type":"request","command":"variables","arguments":{"variablesReference":100000}})");
    input += frame_msg(R"({"seq":9,"type":"request","command":"stepOut"})");
    // Paused back in `main` -> check stackTrace, then continue
    input += frame_msg(R"({"seq":10,"type":"request","command":"stackTrace"})");
    input += frame_msg(R"({"seq":11,"type":"request","command":"continue"})");
    input += frame_msg(R"({"seq":12,"type":"request","command":"disconnect"})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::DapServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string resp = out.str();
    CHECK(resp.find("\"supportsConditionalBreakpoints\":true") != std::string::npos);
    CHECK(resp.find("\"supportsEvaluateForHovers\":true") != std::string::npos);
    CHECK(resp.find("\"name\":\"Globals\"") != std::string::npos);
    // Watch `st.hp + st.mp + i` = 50 + 25 + 2 = 77
    CHECK(resp.find("\"result\":\"77\"") != std::string::npos);
    // Expanded `st` struct fields
    CHECK(resp.find("\"name\":\"hp\",\"value\":\"50\"") != std::string::npos);
    CHECK(resp.find("\"name\":\"mp\",\"value\":\"25\"") != std::string::npos);
    // StepOut returned into `main`
    CHECK(resp.find("\"name\":\"main\"") != std::string::npos);
}

TEST_CASE("CppCodegen emits #line directives pointing to .noxl source and compiles cleanly with -g", "[tooling][codegen]") {
    const std::string code =
        "func double_it(x: int) -> int {\n"
        "    let y = x * 2\n"
        "    y\n"
        "}\n"
        "func main() {\n"
        "    print(double_it(21))\n"
        "}\n";

    nox::SourceFile source("hero_debug.noxl", code);
    nox::DiagnosticEngine diag;
    nox::Lexer lexer(source, diag);
    auto tokens = lexer.tokenize();
    nox::Parser parser(source, tokens, diag);
    auto program = parser.parse_program();
    nox::TypeChecker checker;
    REQUIRE(checker.check(program, diag));

    nox::CppCodegen codegen;
    auto cpp = codegen.generate(program, diag, &source);
    REQUIRE(cpp.has_value());
    CHECK(cpp->find("#line 1 \"hero_debug.noxl\"") != std::string::npos);
    CHECK(cpp->find("#line 2 \"hero_debug.noxl\"") != std::string::npos);
    CHECK(cpp->find("#line 6 \"hero_debug.noxl\"") != std::string::npos);

    // Verify generated C++ with #line compiles cleanly under `-std=c++23 -g -O0` and runs!
    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_line_directive_test";
    std::filesystem::create_directories(tmp_dir);
    const auto cpp_file = tmp_dir / "hero_debug.cpp";
    const auto exe_file = tmp_dir / "hero_debug.exe";
    const auto out_file = tmp_dir / "hero_debug.out.txt";
    {
        std::ofstream f(cpp_file, std::ios::binary);
        f << *cpp;
    }
    REQUIRE(std::system(std::format("g++ -std=c++23 -g -O0 \"{}\" -o \"{}\"", cpp_file.string(), exe_file.string()).c_str()) == 0);
#ifdef _WIN32
    REQUIRE(std::system(std::format("cmd /c \"\"{}\" > \"{}\"\"", exe_file.string(), out_file.string()).c_str()) == 0);
#else
    REQUIRE(std::system(std::format("\"{}\" > \"{}\"", exe_file.string(), out_file.string()).c_str()) == 0);
#endif
    std::ifstream out_f(out_file, std::ios::binary);
    std::ostringstream buf;
    buf << out_f.rdbuf();
    std::string output = buf.str();
    output.erase(std::remove(output.begin(), output.end(), '\r'), output.end());
    CHECK(output == "42\n");
}

TEST_CASE("LSP provides type-aware dot/enum completions, find references, and cross-file rename", "[tooling][lsp]") {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "noxlang_lsp_upgrade_test";
    std::filesystem::create_directories(tmp_dir);
    const auto lib_path = tmp_dir / "shared_math.noxl";
    const auto main_path = tmp_dir / "main_game.noxl";
    {
        std::ofstream f(lib_path, std::ios::binary);
        f << "func compute_bonus(x: int) -> int {\n"
          << "    x + 10\n"
          << "}\n";
    }
    const std::string main_code =
        "import \"shared_math\"\n"            // line 0
        "enum Damage {\n"                      // line 1
        "    Blocked,\n"                       // line 2
        "    Crit(float)\n"                    // line 3
        "}\n"                                  // line 4
        "component Hero {\n"                   // line 5
        "    var hp: int = 100\n"              // line 6
        "    signal on_healed(amount: int)\n"  // line 7
        "    func heal(amount: int) {\n"       // line 8
        "        self.hp += amount\n"          // line 9
        "    }\n"                              // line 10
        "}\n"                                  // line 11
        "func main() {\n"                      // line 12
        "    let hero = Hero(100)\n"           // line 13
        "    let title = \"Knight\"\n"         // line 14
        "    let scores: [int] = [1, 2]\n"     // line 15
        "    let b = compute_bonus(5)\n"       // line 16
        "    hero.heal(5)\n"                   // line 17 (col 10 = `heal`)
        "    hero.\n"                          // line 18 (col 9)
        "    title.\n"                         // line 19 (col 10)
        "    scores.\n"                        // line 20 (col 11)
        "    Damage::\n"                       // line 21 (col 12)
        "}\n";                                 // line 22
    {
        std::ofstream f(main_path, std::ios::binary);
        f << main_code;
    }

    const std::string main_uri = path_to_file_uri(main_path);
    const std::string lib_uri = path_to_file_uri(lib_path);

    std::string input;
    input += frame_msg(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","method":"textDocument/didOpen","params":{{"textDocument":{{"uri":"{}","languageId":"noxl","version":1,"text":"{}"}}}}}})",
        main_uri, escape_json_str(main_code)
    ));
    // 1. `hero.` -> should suggest `hp`, `heal`, `on_healed`
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":2,"method":"textDocument/completion","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":18,"character":9}}}}}})",
        main_uri
    ));
    // 2. `title.` -> should suggest string methods like `to_upper`, `trim`
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":3,"method":"textDocument/completion","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":19,"character":10}}}}}})",
        main_uri
    ));
    // 3. `scores.` -> should suggest list methods like `push`, `remove_at`
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":4,"method":"textDocument/completion","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":20,"character":11}}}}}})",
        main_uri
    ));
    // 4. `Damage::` -> should suggest `Blocked`, `Crit`
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":5,"method":"textDocument/completion","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":21,"character":12}}}}}})",
        main_uri
    ));
    // 5. References for `compute_bonus` (line 16, char 14) -> must span BOTH main_game.noxl AND shared_math.noxl!
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":6,"method":"textDocument/references","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":16,"character":14}}}}}})",
        main_uri
    ));
    // 6. Cross-file Rename `compute_bonus` -> `calc_bonus` across BOTH files!
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":7,"method":"textDocument/rename","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":16,"character":14}},"newName":"calc_bonus"}}}})",
        main_uri
    ));
    // 7. Go-to-Definition on `hero.heal(5)` (line 17, char 10) -> must jump to `func heal` on line 8!
    input += frame_msg(std::format(
        R"({{"jsonrpc":"2.0","id":8,"method":"textDocument/definition","params":{{"textDocument":{{"uri":"{}"}},"position":{{"line":17,"character":10}}}}}})",
        main_uri
    ));
    input += frame_msg(R"({"jsonrpc":"2.0","id":9,"method":"shutdown","params":null})");
    input += frame_msg(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream in(input);
    std::ostringstream out;
    nox::LspServer server(in, out);
    REQUIRE(server.run() == 0);

    const std::string resp = out.str();
    CHECK(resp.find("\"referencesProvider\":true") != std::string::npos);

    // Verify response id=2 (`hero.`) contains Hero members and NOT generic keywords like `while`
    const std::size_t r2 = resp.find("\"id\":2");
    const std::size_t r3 = resp.find("\"id\":3");
    REQUIRE(r2 != std::string::npos);
    REQUIRE(r3 != std::string::npos);
    const std::string hero_comp = resp.substr(r2, r3 - r2);
    CHECK(hero_comp.find("\"label\":\"hp\"") != std::string::npos);
    CHECK(hero_comp.find("\"label\":\"heal\"") != std::string::npos);
    CHECK(hero_comp.find("\"label\":\"on_healed\"") != std::string::npos);
    CHECK(hero_comp.find("\"label\":\"while\"") == std::string::npos);

    // Verify response id=3 (`title.`) contains string methods
    const std::size_t r4 = resp.find("\"id\":4");
    const std::string str_comp = resp.substr(r3, r4 - r3);
    CHECK(str_comp.find("\"label\":\"to_upper\"") != std::string::npos);
    CHECK(str_comp.find("\"label\":\"split\"") != std::string::npos);

    // Verify response id=4 (`scores.`) contains list methods
    const std::size_t r5 = resp.find("\"id\":5");
    const std::string list_comp = resp.substr(r4, r5 - r4);
    CHECK(list_comp.find("\"label\":\"push\"") != std::string::npos);
    CHECK(list_comp.find("\"label\":\"remove_at\"") != std::string::npos);

    // Verify response id=5 (`Damage::`) contains enum variants
    const std::size_t r6 = resp.find("\"id\":6");
    const std::string enum_comp = resp.substr(r5, r6 - r5);
    CHECK(enum_comp.find("\"label\":\"Blocked\"") != std::string::npos);
    CHECK(enum_comp.find("\"label\":\"Crit\"") != std::string::npos);

    // Verify response id=6 (references) includes BOTH main_uri and lib_uri
    const std::size_t r7 = resp.find("\"id\":7");
    const std::string refs_resp = resp.substr(r6, r7 - r6);
    CHECK(refs_resp.find(main_uri) != std::string::npos);
    CHECK(refs_resp.find(lib_uri) != std::string::npos);

    // Verify response id=7 (cross-file rename) edits BOTH main_uri and lib_uri
    const std::size_t r8 = resp.find("\"id\":8");
    const std::string ren_resp = resp.substr(r7, r8 - r7);
    CHECK(ren_resp.find(main_uri) != std::string::npos);
    CHECK(ren_resp.find(lib_uri) != std::string::npos);
    CHECK(ren_resp.find("\"newText\":\"calc_bonus\"") != std::string::npos);

    // Verify response id=8 (method Go-to-Definition on `hero.heal(5)`) jumps to `func heal` on 0-based line 8!
    const std::size_t r9 = resp.find("\"id\":9");
    const std::string def_resp = resp.substr(r8, r9 - r8);
    CHECK(def_resp.find(main_uri) != std::string::npos);
    CHECK(def_resp.find("\"line\":8") != std::string::npos);
}
